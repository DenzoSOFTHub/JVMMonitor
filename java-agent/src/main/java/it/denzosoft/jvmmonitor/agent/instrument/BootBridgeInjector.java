package it.denzosoft.jvmmonitor.agent.instrument;

import javassist.bytecode.ClassFile;

import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.lang.instrument.Instrumentation;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.HashMap;
import java.util.Map;

/**
 * Java 9+ way of putting the bootstrap bridge into the bootstrap class loader without
 * Instrumentation.appendToBootstrapClassLoaderSearch() (which makes the JVM print
 * "Sharing is only supported for boot loader classes because bootstrap classpath has
 * been appended" and disables CDS for every class loaded afterwards by other loaders).
 *
 * BootBridge and BootHandler are copied under new names in package java.lang
 * (java.lang.JvmMonitorBootBridge / java.lang.JvmMonitorBootHandler, all references
 * between them renamed consistently) and defined there with
 * MethodHandles.privateLookupIn(Object.class, ...).defineClass(bytes), after
 * Instrumentation.redefineModule() has opened java.lang of java.base. That step runs in
 * BootClassDefiner, defined in a dedicated class loader: java.lang is opened only to
 * that loader's unnamed module, never to the system class loader's unnamed module that
 * the agent shares with the application. The agent-side handler (BootProbeHandler) is copied as BootProbeHandlerJ9 with
 * its interface renamed the same way and defined in the agent's own loader and package.
 *
 * Every Java 7+/9+ API is called through reflection (Java 6 source compatibility); this
 * class is only loaded when {@link #isSupported()} holds. Any failure is thrown to the
 * caller, which falls back to the bootstrap class path append.
 */
final class BootBridgeInjector {

    static final String BRIDGE_CLASS = "java.lang.JvmMonitorBootBridge";
    static final String HANDLER_CLASS = "java.lang.JvmMonitorBootHandler";
    static final String PROBE_HANDLER_CLASS = "it.denzosoft.jvmmonitor.agent.instrument.BootProbeHandlerJ9";
    static final String DEFINER_CLASS = "it.denzosoft.jvmmonitor.agent.instrument.BootClassDefiner";

    private static final String AGENT_PACKAGE_PREFIX = "it/denzosoft/";

    private BootBridgeInjector() {}

    /** True on Java 9+ (module system present). */
    static boolean isSupported() {
        try {
            Class.class.getMethod("getModule", new Class[0]);
            Class.forName("java.lang.invoke.MethodHandles$Lookup").getMethod("defineClass", new Class[]{byte[].class});
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    /**
     * Define (or reuse, after a detach/re-attach) the java.lang bridge and the matching
     * agent-side handler class.
     */
    static BootBridgeAccess inject(Instrumentation inst) throws Exception {
        byte[][] files = renamedBridgeClasses();
        Class bridge = BootBridgeInstaller.findBootstrapClass(BRIDGE_CLASS);
        if (bridge == null) {
            defineInJavaLang(inst, files);
            bridge = Class.forName(BRIDGE_CLASS, false, null);
        }
        Class handlerType = Class.forName(HANDLER_CLASS, false, null);

        ClassLoader cl = BootBridgeInjector.class.getClassLoader();
        Class impl;
        try {
            impl = Class.forName(PROBE_HANDLER_CLASS, false, cl);
        } catch (ClassNotFoundException e) {
            impl = define(callerLookup(), renamedProbeHandler());
        }
        return new BootBridgeAccess(BRIDGE_CLASS, bridge, handlerType, impl,
                new String[]{HANDLER_CLASS, BRIDGE_CLASS}, files);
    }

    /** Renamed class files of the bridge: [0] the handler interface, [1] the bridge. */
    static byte[][] renamedBridgeClasses() throws IOException {
        ClassLoader cl = BootBridgeInjector.class.getClassLoader();
        Map map = renames();
        byte[][] files = new byte[][] {
            rename(BootBridgeInstaller.readResource(cl, resourceName(BootBridgeInstaller.HANDLER_CLASS)), map),
            rename(BootBridgeInstaller.readResource(cl, resourceName(BootBridgeInstaller.BRIDGE_CLASS)), map)
        };
        /* Bootstrap classes must never reference agent-loader classes */
        for (int i = 0; i < files.length; i++) {
            if (contains(files[i], AGENT_PACKAGE_PREFIX)) {
                throw new IllegalStateException("renamed bridge class still references agent classes");
            }
        }
        return files;
    }

    /** BootProbeHandler renamed to BootProbeHandlerJ9, implementing the java.lang handler. */
    static byte[] renamedProbeHandler() throws IOException {
        ClassLoader cl = BootBridgeInjector.class.getClassLoader();
        Map map = renames();
        map.put(BootBridgeInstaller.PROBE_HANDLER_CLASS.replace('.', '/'), PROBE_HANDLER_CLASS.replace('.', '/'));
        byte[] b = rename(BootBridgeInstaller.readResource(cl, resourceName(BootBridgeInstaller.PROBE_HANDLER_CLASS)), map);
        if (contains(b, "it/denzosoft/jvmmonitor/agent/boot/")) {
            throw new IllegalStateException("renamed probe handler still references the original bridge");
        }
        return b;
    }

    private static Map renames() {
        Map map = new HashMap();
        map.put(BootBridgeInstaller.BRIDGE_CLASS.replace('.', '/'), BRIDGE_CLASS.replace('.', '/'));
        map.put(BootBridgeInstaller.HANDLER_CLASS.replace('.', '/'), HANDLER_CLASS.replace('.', '/'));
        return map;
    }

    private static byte[] rename(byte[] bytes, Map map) throws IOException {
        ClassFile cf = new ClassFile(new DataInputStream(new ByteArrayInputStream(bytes)));
        cf.renameClass(map);
        cf.compact(); /* drop the old names left behind as unused constant pool entries */
        ByteArrayOutputStream bos = new ByteArrayOutputStream();
        DataOutputStream out = new DataOutputStream(bos);
        cf.write(out);
        out.flush();
        return bos.toByteArray();
    }

    /** Full-privilege Lookup on this class (MethodHandles.lookup(), Java 7+). */
    private static Object callerLookup() throws Exception {
        Class mh = Class.forName("java.lang.invoke.MethodHandles");
        Class lookupType = Class.forName("java.lang.invoke.MethodHandles$Lookup");
        Object lookup = invoke(mh.getMethod("lookup", new Class[0]), null, new Object[0]);
        Object lookupClass = invoke(lookupType.getMethod("lookupClass", new Class[0]), lookup, new Object[0]);
        if (lookupClass != BootBridgeInjector.class) {
            throw new IllegalStateException("unexpected lookup class " + lookupClass);
        }
        return lookup;
    }

    /**
     * Run BootClassDefiner from a fresh copy defined in a dedicated class loader, so that
     * java.lang is opened only to that loader's unnamed module.
     */
    private static void defineInJavaLang(Instrumentation inst, byte[][] files) throws Exception {
        ClassLoader agentLoader = BootBridgeInjector.class.getClassLoader();
        byte[] definerBytes = BootBridgeInstaller.readResource(agentLoader, resourceName(DEFINER_CLASS));
        Class definer = new DefinerLoader(agentLoader).define(DEFINER_CLASS, definerBytes);
        if (definer.getClassLoader() == agentLoader) throw new IllegalStateException("definer not isolated");
        Method m = definer.getMethod("defineInJavaLang",
                new Class[]{Instrumentation.class, String[].class, byte[][].class});
        invoke(m, null, new Object[]{inst, new String[]{HANDLER_CLASS, BRIDGE_CLASS}, files});
    }

    /** Throw-away loader holding only the BootClassDefiner copy (other names: parent). */
    static final class DefinerLoader extends ClassLoader {
        DefinerLoader(ClassLoader parent) {
            super(parent);
        }

        Class define(String name, byte[] bytes) {
            return defineClass(name, bytes, 0, bytes.length);
        }
    }

    /** Lookup.defineClass(bytes): same loader, package and protection domain as the lookup class. */
    private static Class define(Object lookup, byte[] bytes) throws Exception {
        Class lookupType = Class.forName("java.lang.invoke.MethodHandles$Lookup");
        Method defineClass = lookupType.getMethod("defineClass", new Class[]{byte[].class});
        return (Class) invoke(defineClass, lookup, new Object[]{bytes});
    }

    private static Object invoke(Method m, Object target, Object[] args) throws Exception {
        try {
            return m.invoke(target, args);
        } catch (InvocationTargetException e) {
            Throwable cause = e.getCause();
            if (cause instanceof Exception) throw (Exception) cause;
            if (cause instanceof Error) throw (Error) cause;
            throw e;
        }
    }

    private static String resourceName(String className) {
        return className.replace('.', '/') + ".class";
    }

    private static boolean contains(byte[] haystack, String s) {
        byte[] n;
        try {
            n = s.getBytes("UTF-8");
        } catch (java.io.UnsupportedEncodingException e) {
            return true;
        }
        outer:
        for (int i = 0; i + n.length <= haystack.length; i++) {
            for (int j = 0; j < n.length; j++) {
                if (haystack[i + j] != n[j]) continue outer;
            }
            return true;
        }
        return false;
    }
}
