package it.denzosoft.jvmmonitor.agent.collector;

import it.denzosoft.jvmmonitor.agent.module.Module;
import it.denzosoft.jvmmonitor.agent.instrument.BootBridgeInstaller;
import it.denzosoft.jvmmonitor.agent.instrument.InstrumentationRecorder;
import it.denzosoft.jvmmonitor.agent.instrument.ParamSerializer;
import it.denzosoft.jvmmonitor.agent.instrument.ProbeRegistry;
import it.denzosoft.jvmmonitor.agent.instrument.ProbeTransformer;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.util.AgentLogger;

import java.lang.instrument.Instrumentation;
import java.util.*;

/**
 * Manages bytecode instrumentation via Javassist.
 * Activated by the collector's INSTR_CMD_CONFIGURE + INSTR_CMD_START commands.
 * Configures probes and application packages, then installs a ClassFileTransformer.
 */
public class InstrumentationCollector implements Module {

    private final MessageQueue queue;
    private final Instrumentation instrumentation;
    private volatile boolean active;
    private ProbeTransformer transformer;
    private volatile Set activeProbes = new HashSet();
    private volatile Set appPackages = new HashSet();

    public InstrumentationCollector(MessageQueue queue, Instrumentation instrumentation) {
        this.queue = queue;
        this.instrumentation = instrumentation;
        InstrumentationRecorder.init(queue);
    }

    public String getName() { return "instrumentation"; }
    public int getMaxLevel() { return 3; }
    public boolean isCore() { return false; }
    public boolean isActive() { return active; }

    /**
     * Configure which probes and packages to instrument.
     * Called before activate().
     */
    public void configure(String[] packages, String[] probes) {
        /* Build new sets and swap atomically to avoid concurrent read seeing empty state */
        Set newPackages = new HashSet();
        Set newProbes = new HashSet();
        for (int i = 0; i < packages.length; i++) {
            String pkg = packages[i].trim();
            if (pkg.length() > 0) newPackages.add(pkg);
        }
        for (int i = 0; i < probes.length; i++) {
            String probe = probes[i].trim().toLowerCase();
            if (probe.length() > 0) newProbes.add(probe);
        }
        appPackages = newPackages;
        activeProbes = newProbes;
        AgentLogger.info("Instrumentation configured: packages=" + appPackages + " probes=" + activeProbes);
    }

    /** Enable/disable parameter capture. */
    public void setCaptureParams(boolean enabled) {
        ParamSerializer.setEnabled(enabled);
        AgentLogger.info("Parameter capture " + (enabled ? "enabled" : "disabled"));
    }

    /** Set max length for serialized values. -1 = unlimited. */
    public void setMaxValueLength(int maxLen) {
        ParamSerializer.setMaxValueLength(maxLen);
        AgentLogger.info("Max value length: " + (maxLen < 0 ? "unlimited" : maxLen));
    }

    public void activate(int level) {
        if (active) return;
        if (instrumentation == null) {
            AgentLogger.error("Instrumentation not available (not loaded as java agent)");
            return;
        }
        if (activeProbes.isEmpty()) {
            AgentLogger.error("No probes configured. Call configure() first.");
            return;
        }

        /* Probes on JDK classes (FileInputStream, Socket, Timer, ...) need the bootstrap bridge */
        if (ProbeRegistry.needsBootstrapBridge(activeProbes)) {
            BootBridgeInstaller.install(instrumentation);
        }

        active = true;
        InstrumentationRecorder.setRecording(true);

        /* Install ClassFileTransformer */
        transformer = new ProbeTransformer(activeProbes, appPackages);
        instrumentation.addTransformer(transformer, true);

        AgentLogger.info("Instrumentation activated with " + activeProbes.size() + " probes");

        /* Retransform already loaded classes that match probe targets */
        retransformLoadedClasses();
    }

    public void deactivate() {
        active = false;
        InstrumentationRecorder.setRecording(false);
        if (transformer != null && instrumentation != null) {
            ProbeTransformer removed = transformer;
            transformer = null;
            instrumentation.removeTransformer(removed);
            int restored = restoreOriginalBytecode(removed);
            AgentLogger.info("Instrumentation deactivated (" + removed.getTransformedCount() +
                    " classes were instrumented, " + restored + " restored)");
        }
    }

    /**
     * Retransform the classes instrumented by the (already removed) transformer so that
     * they get their original bytecode back. Without this, the injected calls stay in
     * place after stop/detach.
     */
    private int restoreOriginalBytecode(ProbeTransformer removed) {
        int restored = 0;
        try {
            if (!instrumentation.isRetransformClassesSupported()) return 0;
            List classes = removed.findTransformedClasses(instrumentation.getAllLoadedClasses());
            for (int i = 0; i < classes.size(); i++) {
                Class c = (Class) classes.get(i);
                try {
                    instrumentation.retransformClasses(new Class[]{c});
                    restored++;
                } catch (Throwable t) {
                    AgentLogger.debug("Cannot restore " + c.getName() + ": " + t);
                }
            }
        } catch (Throwable t) {
            AgentLogger.debug("Restore of instrumented classes failed: " + t);
        }
        return restored;
    }

    private void retransformLoadedClasses() {
        if (instrumentation == null) return;

        Class[] loaded = instrumentation.getAllLoadedClasses();
        Set targets = it.denzosoft.jvmmonitor.agent.instrument.ProbeRegistry
                .getTargetClassNames(activeProbes);

        int retransformed = 0;
        for (int i = 0; i < loaded.length; i++) {
            ClassLoader cl;
            try {
                cl = loaded[i].getClassLoader();
            } catch (Throwable t) {
                continue;
            }
            if (loaded[i].isInterface() || loaded[i].isArray()) continue;
            String internalName = loaded[i].getName().replace('.', '/');
            boolean isTarget;
            if (cl == null) {
                /* Bootstrap classes (loaded before premain): exact probe targets only, and
                 * only when the bootstrap bridge is available (injected code calls it) */
                if (!BootBridgeInstaller.isAvailable() || !targets.contains(internalName)) continue;
                isTarget = true;
            } else {
                isTarget = targets.contains(internalName) || extendsTarget(loaded[i], targets);
            }

            /* Check app packages */
            boolean isAppClass = false;
            if (!isTarget && activeProbes.contains("spring")) {
                String dotName = loaded[i].getName();
                Iterator it = appPackages.iterator();
                while (it.hasNext()) {
                    if (dotName.startsWith((String) it.next())) {
                        isAppClass = true;
                        break;
                    }
                }
            }

            if ((isTarget || isAppClass) && instrumentation.isModifiableClass(loaded[i])) {
                try {
                    instrumentation.retransformClasses(loaded[i]);
                    retransformed++;
                } catch (Throwable e) {
                    AgentLogger.debug("Cannot retransform " + loaded[i].getName() + ": " + e);
                }
            }
        }

        AgentLogger.info("Retransformed " + retransformed + " already-loaded classes");
    }

    /** True if a superclass or an implemented interface (transitively) is a probe target. */
    private static boolean extendsTarget(Class c, Set targets) {
        try {
            Set seen = new HashSet();
            List todo = new ArrayList();
            todo.add(c);
            while (!todo.isEmpty()) {
                Class k = (Class) todo.remove(todo.size() - 1);
                if (k == null || !seen.add(k)) continue;
                if (k != c && targets.contains(k.getName().replace('.', '/'))) return true;
                todo.add(k.getSuperclass());
                Class[] itfs = k.getInterfaces();
                for (int i = 0; i < itfs.length; i++) todo.add(itfs[i]);
            }
        } catch (Throwable t) { /* ignore */ }
        return false;
    }
}
