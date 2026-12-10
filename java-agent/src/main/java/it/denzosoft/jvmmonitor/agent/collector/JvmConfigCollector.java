package it.denzosoft.jvmmonitor.agent.collector;

import it.denzosoft.jvmmonitor.agent.module.Module;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter;
import it.denzosoft.jvmmonitor.agent.util.AgentLogger;

import java.lang.management.ManagementFactory;
import java.lang.management.RuntimeMXBean;
import java.util.ArrayList;
import java.util.List;
import java.util.Properties;

/**
 * Sends the JVM startup configuration (vm arguments, java version, key system
 * properties) once when the module is activated. All data comes from JMX
 * RuntimeMXBean which is always available without any special flags.
 *
 * This is a core collector so the collector-side JvmFlagsRule can run
 * without user intervention.
 */
public class JvmConfigCollector implements Module {

    private static final int MSG_JVM_CONFIG = 0xD3;

    /* System properties we care about for flag analysis. Keep short to stay
     * within the 8KB protocol payload limit. */
    private static final String[] RELEVANT_PROPS = {
            "java.vm.name", "java.vm.vendor", "java.vm.version", "java.version",
            "java.runtime.version", "os.name", "os.arch", "os.version",
            "user.timezone", "file.encoding", "java.io.tmpdir"
    };

    private final MessageQueue queue;
    private volatile boolean active;

    public JvmConfigCollector(MessageQueue queue) {
        this.queue = queue;
    }

    public String getName() { return "jvmconfig"; }
    public int getMaxLevel() { return 1; }
    public boolean isCore() { return true; }
    public boolean isActive() { return active; }

    public void activate(int level) {
        if (active) return;
        active = true;
        sendConfig();
    }

    public void deactivate() {
        active = false;
    }

    private void sendConfig() {
        try {
            RuntimeMXBean rt = ManagementFactory.getRuntimeMXBean();
            List<String> vmArgs = rt.getInputArguments();
            Properties sys = System.getProperties();

            String javaVersion = ProtocolWriter.truncateUtf8(sys.getProperty("java.version", ""), 256);
            String vmName = ProtocolWriter.truncateUtf8(sys.getProperty("java.vm.name", ""), 256);
            String vmVendor = ProtocolWriter.truncateUtf8(sys.getProperty("java.vm.vendor", ""), 256);
            String javaHome = ProtocolWriter.truncateUtf8(sys.getProperty("java.home", ""), 1024);

            ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
            pb.writeU64(System.currentTimeMillis());
            pb.writeString(javaVersion);
            pb.writeString(vmName);
            pb.writeString(vmVendor);
            pb.writeString(javaHome);
            pb.writeU64(rt.getStartTime());
            pb.writeU64(rt.getUptime());
            pb.writeI32(Runtime.getRuntime().availableProcessors());

            /* Byte budget: header strings + properties are written in full (bounded),
             * vm args fill the remaining space. */
            String[] propValues = new String[RELEVANT_PROPS.length];
            int budget = ProtocolWriter.MAX_PAYLOAD - 8 - 8 - 8 - 4 - 2 - 2
                    - (2 + ProtocolWriter.utf8Length(javaVersion))
                    - (2 + ProtocolWriter.utf8Length(vmName))
                    - (2 + ProtocolWriter.utf8Length(vmVendor))
                    - (2 + ProtocolWriter.utf8Length(javaHome));
            for (int i = 0; i < RELEVANT_PROPS.length; i++) {
                propValues[i] = ProtocolWriter.truncateUtf8(sys.getProperty(RELEVANT_PROPS[i], ""), 256);
                budget -= 2 + ProtocolWriter.utf8Length(RELEVANT_PROPS[i]) + 2 + ProtocolWriter.utf8Length(propValues[i]);
            }

            int argCount = vmArgs != null ? vmArgs.size() : 0;
            /* Cap at 256 args, truncate each to 512 bytes, stop when the budget is used up */
            if (argCount > 256) argCount = 256;
            List<String> args = new ArrayList<String>();
            for (int i = 0; i < argCount; i++) {
                String a = vmArgs.get(i);
                a = ProtocolWriter.truncateUtf8(a != null ? a : "", 512);
                int size = 2 + ProtocolWriter.utf8Length(a);
                if (size > budget) break;
                budget -= size;
                args.add(a);
            }
            argCount = args.size();
            pb.writeU16(argCount);
            for (int i = 0; i < argCount; i++) {
                pb.writeString(args.get(i));
            }

            pb.writeU16(RELEVANT_PROPS.length);
            for (int i = 0; i < RELEVANT_PROPS.length; i++) {
                pb.writeString(RELEVANT_PROPS[i]);
                pb.writeString(propValues[i]);
            }

            queue.enqueue(pb.buildMessage(MSG_JVM_CONFIG));
            AgentLogger.info("JvmConfig sent: " + argCount + " vm args");
        } catch (Exception e) {
            AgentLogger.error("JvmConfig send failed: " + e.getMessage());
        }
    }
}
