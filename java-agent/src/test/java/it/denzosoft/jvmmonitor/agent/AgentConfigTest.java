package it.denzosoft.jvmmonitor.agent;

import org.junit.Test;
import static org.junit.Assert.*;

public class AgentConfigTest {

    @Test
    public void defaultsListenOnAllInterfaces() {
        AgentConfig c = new AgentConfig(null);
        assertEquals(9090, c.getPort());
        assertNull(c.getBindAddress());
    }

    @Test
    public void parsesPortAndBind() {
        AgentConfig c = new AgentConfig("port=9191,bind=127.0.0.1");
        assertEquals(9191, c.getPort());
        assertEquals("127.0.0.1", c.getBindAddress());
    }

    @Test
    public void acceptsColonSeparator() {
        AgentConfig c = new AgentConfig("port:9292;interval:1000");
        assertEquals(9292, c.getPort());
        assertEquals(1000, c.getMonitorInterval());
    }
}
