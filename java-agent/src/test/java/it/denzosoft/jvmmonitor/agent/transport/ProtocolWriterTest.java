package it.denzosoft.jvmmonitor.agent.transport;

import org.junit.Test;

import static org.junit.Assert.*;

public class ProtocolWriterTest {

    @Test
    public void truncateUtf8KeepsWholeCharacters() throws Exception {
        assertEquals("abc", ProtocolWriter.truncateUtf8("abc", 10));
        assertEquals("ab", ProtocolWriter.truncateUtf8("abc", 2));
        /* e-acute is 2 bytes in UTF-8 */
        assertEquals("a", ProtocolWriter.truncateUtf8("a\u00e9", 2));
        assertEquals("a\u00e9", ProtocolWriter.truncateUtf8("a\u00e9", 3));
        /* a surrogate pair (4 bytes) is never split */
        String emoji = "x\ud83d\ude00";
        assertEquals("x", ProtocolWriter.truncateUtf8(emoji, 4));
        assertEquals(emoji, ProtocolWriter.truncateUtf8(emoji, 5));
        assertEquals("", ProtocolWriter.truncateUtf8(null, 5));
    }

    @Test
    public void utf8LengthMatchesEncoder() throws Exception {
        String s = "plain \u00e9\u20ac \ud83d\ude00";
        assertEquals(s.getBytes("UTF-8").length, ProtocolWriter.utf8Length(s));
    }

    @Test
    public void queueDropsOversizedPayloads() throws Exception {
        MessageQueue q = new MessageQueue(10);
        q.enqueue(ProtocolWriter.buildMessage(0x10, new byte[ProtocolWriter.MAX_PAYLOAD + 1]));
        assertTrue(q.isEmpty());
        assertEquals(1, q.getDroppedCount());
        q.enqueue(ProtocolWriter.buildMessage(0x10, new byte[ProtocolWriter.MAX_PAYLOAD]));
        assertEquals(1, q.size());
    }
}
