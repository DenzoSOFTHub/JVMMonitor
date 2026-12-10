package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.util.AgentLogger;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.lang.instrument.Instrumentation;
import java.util.jar.JarEntry;
import java.util.jar.JarFile;
import java.util.jar.JarOutputStream;

/**
 * Makes a bridge class reachable from the bootstrap class loader so that probe code
 * injected into bootstrap and platform classes (FileInputStream, Socket, Timer, ...) can
 * reach the agent.
 *
 * Java 9+: the bridge classes are copied under new names into package java.lang and
 * defined directly in the bootstrap loader (see BootBridgeInjector). Nothing is appended
 * to the bootstrap class path, so the JVM prints no CDS warning and class data sharing
 * stays enabled for application classes.
 *
 * Fallback (Java 8 and older, or if the injection fails): BootBridge and BootHandler are
 * copied from the agent jar into a temporary jar that is appended with
 * Instrumentation.appendToBootstrapClassLoaderSearch() (the JVM then disables CDS for
 * application classes and, on Java 9+, prints a warning).
 *
 * This happens lazily, the first time probes targeting JDK classes are activated. The
 * name of the installed bridge class ({@link #bridgeClassName()}) is what the generated
 * probe code calls. The installed bridge is verified (bootstrap classes, handler
 * assignable) before it is enabled. If anything fails, the agent keeps working and
 * bootstrap/platform classes are simply not instrumented.
 *
 * This class must not name BootBridge / BootHandler / BootProbeHandler as types.
 *
 * It also owns the agent-side per-thread suppression flag: I/O done by the agent itself
 * (logger, transport, collectors, class file transformers) is never recorded.
 */
public final class BootBridgeInstaller {

    static final String BRIDGE_CLASS = "it.denzosoft.jvmmonitor.agent.boot.BootBridge";
    static final String HANDLER_CLASS = "it.denzosoft.jvmmonitor.agent.boot.BootHandler";
    static final String PROBE_HANDLER_CLASS = "it.denzosoft.jvmmonitor.agent.instrument.BootProbeHandler";
    private static final String[] BRIDGE_RESOURCES = {
        "it/denzosoft/jvmmonitor/agent/boot/BootBridge.class",
        "it/denzosoft/jvmmonitor/agent/boot/BootHandler.class"
    };

    private static volatile boolean available;
    private static volatile boolean failed;
    /* Unit tests: the bridge is the class path copy, treat bootstrap classes as able to see it */
    private static volatile boolean testMode;
    /* The installed bridge (kept after uninstall: the bootstrap classes stay defined) */
    private static volatile BootBridgeAccess access;

    /* Agent-side suppression depth per thread (int[1]) */
    private static final ThreadLocal SUPPRESS = new ThreadLocal() {
        protected Object initialValue() { return new int[1]; }
    };

    private BootBridgeInstaller() {}

    /** True if probes can be injected into bootstrap/platform classes. */
    public static boolean isAvailable() {
        return available;
    }

    /** Binary name of the installed bridge class, called by generated probe code. */
    static String bridgeClassName() {
        BootBridgeAccess a = access;
        return a != null ? a.bridgeName : BRIDGE_CLASS;
    }

    /** Let Javassist resolve bridge classes that exist only in memory (Java 9+ injection). */
    static void addBridgeClassPath(javassist.ClassPool pool) {
        BootBridgeAccess a = access;
        if (a != null) a.addClassPath(pool);
    }

    /**
     * Install the bridge in the bootstrap loader (once per JVM) and the recorder handler.
     * Idempotent; safe to call again after a detach/re-attach.
     */
    public static synchronized boolean install(Instrumentation inst) {
        if (available) return true;
        if (failed || inst == null) return false;
        suppress();
        try {
            BootBridgeAccess a = null;
            String how;
            if (findBootstrapClass(BRIDGE_CLASS) != null) {
                /* appended by an earlier install in this JVM */
                a = appendedBridge();
                how = "bootstrap class path";
            } else {
                how = "injected into java.base";
                if (BootBridgeInjector.isSupported()) {
                    try {
                        a = BootBridgeInjector.inject(inst);
                    } catch (Throwable t) {
                        AgentLogger.info("Bootstrap bridge injection failed (" + t
                                + "), appending it to the bootstrap class path");
                    }
                }
                if (a == null) {
                    inst.appendToBootstrapClassLoaderSearch(new JarFile(buildBridgeJar()));
                    a = appendedBridge();
                    how = "bootstrap class path";
                }
            }
            if (!a.isBootstrapBridge()) {
                failed = true;
                AgentLogger.error("Bootstrap bridge identity mismatch: bootstrap/platform classes will not be instrumented");
                return false;
            }
            a.installHandler();
            access = a;
            available = true;
            AgentLogger.info("Bootstrap bridge installed (" + how + ", " + a.bridgeName
                    + "): JDK classes (file, socket, HTTP, timers) can be instrumented");
            return true;
        } catch (Throwable t) {
            failed = true;
            AgentLogger.error("Bootstrap bridge not available, bootstrap/platform classes will not be instrumented: " + t);
            return false;
        } finally {
            unsuppress();
        }
    }

    /** Bridge appended to the bootstrap search path; loads BootProbeHandler (after the append). */
    private static BootBridgeAccess appendedBridge() throws Exception {
        return new BootBridgeAccess(BRIDGE_CLASS,
                Class.forName(BRIDGE_CLASS, false, null),
                Class.forName(HANDLER_CLASS, false, null),
                Class.forName(PROBE_HANDLER_CLASS, false, BootBridgeInstaller.class.getClassLoader()),
                null, null);
    }

    /** Remove the handler (agent shutdown). Call after the bytecode has been restored. */
    public static synchronized void uninstall() {
        if (!available) return;
        available = false;
        try {
            BootBridgeAccess a = access;
            if (a != null) a.clearHandler();
        } catch (Throwable t) { /* ignore */ }
    }

    /** Suppress recording of bootstrap probes on the current thread (agent-internal I/O). */
    public static void suppress() {
        try {
            ((int[]) SUPPRESS.get())[0]++;
        } catch (Throwable t) { /* ignore */ }
    }

    /** Undo one {@link #suppress()}. */
    public static void unsuppress() {
        try {
            int[] s = (int[]) SUPPRESS.get();
            if (s[0] > 0) s[0]--;
        } catch (Throwable t) { /* ignore */ }
    }

    /** True if recording is suppressed on the current thread. */
    public static boolean isSuppressed() {
        try {
            return ((int[]) SUPPRESS.get())[0] != 0;
        } catch (Throwable t) {
            return true;
        }
    }

    /**
     * Mark the current thread as an agent thread: probes never record on it.
     * Called at the start of every agent thread.
     */
    public static void suppressCurrentThread() {
        suppress();
    }

    /** True if the given loader resolves BootBridge to the bootstrap copy. */
    static boolean canSeeBridge(ClassLoader loader) {
        if (!available) return false;
        if (loader == null && testMode) return true;
        BootBridgeAccess a = access;
        return a != null && a.canSee(loader);
    }

    /** For tests: enable the bridge as loaded by the test class path (no bootstrap append). */
    static synchronized void enableForTests() {
        try {
            ClassLoader cl = BootBridgeInstaller.class.getClassLoader();
            BootBridgeAccess a = new BootBridgeAccess(BRIDGE_CLASS,
                    Class.forName(BRIDGE_CLASS, true, cl),
                    Class.forName(HANDLER_CLASS, true, cl),
                    Class.forName(PROBE_HANDLER_CLASS, true, cl),
                    null, null);
            a.installHandler();
            access = a;
        } catch (Exception e) {
            throw new IllegalStateException("test bridge: " + e);
        }
        testMode = true;
        available = true;
    }

    /** For tests. */
    static synchronized void disableForTests() {
        try {
            BootBridgeAccess a = access;
            if (a != null) a.clearHandler();
        } catch (Exception e) { /* ignore */ }
        access = null;
        available = false;
        testMode = false;
    }

    /** The bootstrap class with this name, or null. */
    static Class findBootstrapClass(String name) {
        try {
            return Class.forName(name, false, null);
        } catch (Throwable t) {
            return null;
        }
    }

    private static File buildBridgeJar() throws IOException {
        File jar = File.createTempFile("jvmmonitor-boot", ".jar");
        jar.deleteOnExit();
        ClassLoader cl = BootBridgeInstaller.class.getClassLoader();
        JarOutputStream out = new JarOutputStream(new FileOutputStream(jar));
        try {
            for (int i = 0; i < BRIDGE_RESOURCES.length; i++) {
                byte[] bytes = readResource(cl, BRIDGE_RESOURCES[i]);
                JarEntry e = new JarEntry(BRIDGE_RESOURCES[i]);
                out.putNextEntry(e);
                out.write(bytes);
                out.closeEntry();
            }
        } finally {
            out.close();
        }
        return jar;
    }

    static byte[] readResource(ClassLoader cl, String name) throws IOException {
        InputStream in = cl != null ? cl.getResourceAsStream(name) : ClassLoader.getSystemResourceAsStream(name);
        if (in == null) throw new IOException("resource not found: " + name);
        try {
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) bos.write(buf, 0, n);
            return bos.toByteArray();
        } finally {
            in.close();
        }
    }
}
