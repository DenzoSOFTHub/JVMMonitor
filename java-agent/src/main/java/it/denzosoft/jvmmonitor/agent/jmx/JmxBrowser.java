package it.denzosoft.jvmmonitor.agent.jmx;

import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.transport.ProtocolWriter;
import it.denzosoft.jvmmonitor.agent.util.AgentLogger;

import javax.management.MBeanAttributeInfo;
import javax.management.MBeanInfo;
import javax.management.MBeanServer;
import javax.management.ObjectName;
import javax.management.openmbean.CompositeData;
import javax.management.openmbean.TabularData;
import java.lang.management.ManagementFactory;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;

/**
 * JMX browser handler: replies to DIAG_CMD_JMX_LIST_MBEANS (0x33) and
 * DIAG_CMD_JMX_GET_ATTRS (0x34) using the platform MBeanServer.
 *
 * Responses use MSG_JMX_DATA (0xB0) with a leading subtype byte:
 *   0x01 = MBEAN_LIST
 *   0x02 = MBEAN_ATTRS
 *
 * CompositeData values are decomposed into multiple (name.subkey, value)
 * entries so the collector tree can show them as expandable groups.
 */
public final class JmxBrowser {

    private static final int MSG_JMX_DATA = 0xB0;
    private static final int SUBTYPE_MBEAN_LIST = 0x01;
    private static final int SUBTYPE_MBEAN_ATTRS = 0x02;

    /* Keep well under the 8KB protocol payload cap to leave room for headers */
    private static final int MAX_PAYLOAD_BUDGET = 7800;
    private static final int MAX_STRING_LEN = 500;

    private JmxBrowser() {}

    /** Respond to DIAG_CMD_JMX_LIST_MBEANS: send the list of all MBean names. */
    public static void handleListMBeans(MessageQueue queue) {
        try {
            MBeanServer server = ManagementFactory.getPlatformMBeanServer();
            Set<ObjectName> names = server.queryNames(null, null);

            ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
            pb.writeU8(SUBTYPE_MBEAN_LIST);
            pb.writeU64(System.currentTimeMillis());

            /* Collect the names that fit the byte budget first, then write the count */
            int budget = MAX_PAYLOAD_BUDGET - 1 - 8 - 2;
            List<String> fit = new ArrayList<String>();
            for (ObjectName name : names) {
                if (fit.size() >= 500) break;
                String s = ProtocolWriter.truncateUtf8(name.toString(), MAX_STRING_LEN);
                int size = 2 + ProtocolWriter.utf8Length(s);
                if (size > budget) break;
                budget -= size;
                fit.add(s);
            }
            pb.writeU16(fit.size());
            for (int i = 0; i < fit.size(); i++) {
                pb.writeString(fit.get(i));
            }
            int sent = fit.size();
            queue.enqueue(pb.buildMessage(MSG_JMX_DATA));
            AgentLogger.debug("JMX: sent " + sent + " MBean names");
        } catch (Exception e) {
            AgentLogger.error("JMX list failed: " + e.getMessage());
        }
    }

    /** Respond to DIAG_CMD_JMX_GET_ATTRS: send attributes for a specific MBean. */
    public static void handleGetAttrs(String mbeanName, MessageQueue queue) {
        try {
            MBeanServer server = ManagementFactory.getPlatformMBeanServer();
            ObjectName objName = new ObjectName(mbeanName);
            MBeanInfo info = server.getMBeanInfo(objName);
            MBeanAttributeInfo[] attrInfos = info.getAttributes();

            ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
            pb.writeU8(SUBTYPE_MBEAN_ATTRS);
            pb.writeU64(System.currentTimeMillis());
            pb.writeString(mbeanName);

            /* Each entry: (key_string, value_string). Terminated with empty key.
             * Budget in UTF-8 bytes: header + name + terminator (2 empty strings). */
            int budget = MAX_PAYLOAD_BUDGET - 1 - 8 - 2 - ProtocolWriter.utf8Length(mbeanName) - 4;

            for (int i = 0; i < attrInfos.length && budget > 0; i++) {
                MBeanAttributeInfo ai = attrInfos[i];
                if (!ai.isReadable()) continue;

                Object value;
                try {
                    value = server.getAttribute(objName, ai.getName());
                } catch (Throwable t) {
                    continue;
                }
                if (value == null) {
                    budget -= appendPair(pb, ai.getName(), "null", budget);
                    continue;
                }

                if (value instanceof CompositeData) {
                    /* Decompose: emit "attr.subkey" = subvalue for each composite field */
                    CompositeData cd = (CompositeData) value;
                    for (Object keyObj : cd.getCompositeType().keySet()) {
                        String k = keyObj.toString();
                        Object sub = cd.get(k);
                        int w = appendPair(pb, ai.getName() + "." + k, formatValue(sub), budget);
                        budget -= w;
                        if (budget <= 0) break;
                    }
                } else if (value instanceof TabularData) {
                    budget -= appendPair(pb, ai.getName(), "<TabularData rows=" + ((TabularData) value).size() + ">", budget);
                } else if (value.getClass().isArray()) {
                    budget -= appendPair(pb, ai.getName(), formatArray(value), budget);
                } else {
                    budget -= appendPair(pb, ai.getName(), formatValue(value), budget);
                }
            }

            /* Terminator: empty key */
            pb.writeString("");
            pb.writeString("");

            queue.enqueue(pb.buildMessage(MSG_JMX_DATA));
            AgentLogger.debug("JMX: sent attrs for " + mbeanName);
        } catch (Exception e) {
            AgentLogger.debug("JMX get attrs failed for " + mbeanName + ": " + e.getMessage());
            /* Send an error response so the collector doesn't hang */
            try {
                ProtocolWriter.PayloadBuilder pb = ProtocolWriter.payload();
                pb.writeU8(SUBTYPE_MBEAN_ATTRS);
                pb.writeU64(System.currentTimeMillis());
                pb.writeString(mbeanName);
                pb.writeString("_error");
                pb.writeString(ProtocolWriter.truncateUtf8(
                        e.getClass().getSimpleName() + ": " + e.getMessage(), 1000));
                pb.writeString("");
                pb.writeString("");
                queue.enqueue(pb.buildMessage(MSG_JMX_DATA));
            } catch (Exception ignored) { /* swallow */ }
        }
    }

    /**
     * Append a (key, value) pair if its UTF-8 size fits the remaining budget.
     * Returns the number of bytes written, or budget + 1 when the pair does not fit:
     * nothing is written and the caller's remaining budget becomes negative, which
     * stops the enumeration.
     */
    private static int appendPair(ProtocolWriter.PayloadBuilder pb, String key, String value, int budget)
            throws java.io.IOException {
        if (key == null) key = "";
        if (value == null) value = "null";
        key = ProtocolWriter.truncateUtf8(key, 200);
        value = ProtocolWriter.truncateUtf8(value, MAX_STRING_LEN);
        int size = 4 + ProtocolWriter.utf8Length(key) + ProtocolWriter.utf8Length(value);
        if (size > budget) return budget + 1;
        pb.writeString(key);
        pb.writeString(value);
        return size;
    }

    private static String formatValue(Object v) {
        if (v == null) return "null";
        if (v.getClass().isArray()) return formatArray(v);
        return v.toString();
    }

    private static String formatArray(Object arr) {
        if (arr instanceof Object[]) {
            Object[] a = (Object[]) arr;
            if (a.length == 0) return "[]";
            StringBuilder sb = new StringBuilder("[");
            int limit = Math.min(a.length, 10);
            for (int i = 0; i < limit; i++) {
                if (i > 0) sb.append(", ");
                sb.append(a[i] != null ? a[i].toString() : "null");
            }
            if (a.length > limit) sb.append(", ... (").append(a.length).append(" total)");
            sb.append("]");
            return sb.toString();
        }
        if (arr instanceof long[]) return java.util.Arrays.toString((long[]) arr);
        if (arr instanceof int[]) return java.util.Arrays.toString((int[]) arr);
        if (arr instanceof double[]) return java.util.Arrays.toString((double[]) arr);
        if (arr instanceof boolean[]) return java.util.Arrays.toString((boolean[]) arr);
        return arr.toString();
    }
}
