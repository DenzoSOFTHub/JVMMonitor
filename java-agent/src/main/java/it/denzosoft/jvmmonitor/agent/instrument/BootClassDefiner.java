package it.denzosoft.jvmmonitor.agent.instrument;

import java.lang.instrument.Instrumentation;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.util.Collections;
import java.util.Map;
import java.util.Set;

/**
 * Defines classes in package java.lang of the bootstrap loader (Java 9+).
 *
 * This class is NOT used from the agent's own class loader: BootBridgeInjector defines a
 * fresh copy of it in a dedicated, throw-away class loader, so it lives in an unnamed
 * module of its own. java.lang (module java.base) is opened only to that module, never
 * to the unnamed module of the system class loader, which the agent shares with the
 * application. The copy and its loader become unreachable after the injection.
 *
 * Self-contained: it references JDK classes only (every Java 7+/9+ API through
 * reflection, Java 6 source compatibility).
 */
public final class BootClassDefiner {

    private BootClassDefiner() {}

    /**
     * Open java.lang to this class's module, then define each class file not already
     * present with MethodHandles.privateLookupIn(Object.class, lookup()).defineClass().
     */
    public static void defineInJavaLang(Instrumentation inst, String[] names, byte[][] classFiles)
            throws Exception {
        Class moduleType = Class.forName("java.lang.Module");
        Method getModule = Class.class.getMethod("getModule", new Class[0]);
        Object javaBase = getModule.invoke(Object.class, new Object[0]);
        Object self = getModule.invoke(BootClassDefiner.class, new Object[0]);
        Method isOpen = moduleType.getMethod("isOpen", new Class[]{String.class, moduleType});
        if (!((Boolean) isOpen.invoke(javaBase, new Object[]{"java.lang", self})).booleanValue()) {
            Method redefineModule = Instrumentation.class.getMethod("redefineModule",
                    new Class[]{moduleType, Set.class, Map.class, Map.class, Set.class, Map.class});
            invoke(redefineModule, inst, new Object[]{javaBase, Collections.EMPTY_SET, Collections.EMPTY_MAP,
                    Collections.singletonMap("java.lang", Collections.singleton(self)),
                    Collections.EMPTY_SET, Collections.EMPTY_MAP});
        }

        Class mh = Class.forName("java.lang.invoke.MethodHandles");
        Class lookupType = Class.forName("java.lang.invoke.MethodHandles$Lookup");
        Object lookup = invoke(mh.getMethod("lookup", new Class[0]), null, new Object[0]);
        if (invoke(lookupType.getMethod("lookupClass", new Class[0]), lookup, new Object[0]) != BootClassDefiner.class) {
            throw new IllegalStateException("unexpected lookup class");
        }
        Object javaLang = invoke(mh.getMethod("privateLookupIn", new Class[]{Class.class, lookupType}),
                null, new Object[]{Object.class, lookup});
        Method defineClass = lookupType.getMethod("defineClass", new Class[]{byte[].class});
        for (int i = 0; i < classFiles.length; i++) {
            if (isBootstrapClass(names[i])) continue;
            invoke(defineClass, javaLang, new Object[]{classFiles[i]});
        }
    }

    private static boolean isBootstrapClass(String name) {
        try {
            Class.forName(name, false, null);
            return true;
        } catch (Throwable t) {
            return false;
        }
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
}
