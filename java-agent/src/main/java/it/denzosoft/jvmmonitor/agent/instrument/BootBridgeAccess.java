package it.denzosoft.jvmmonitor.agent.instrument;

import javassist.ByteArrayClassPath;
import javassist.ClassPool;

import java.lang.reflect.Constructor;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

/**
 * The installed bootstrap bridge, accessed only through reflection so that no agent class
 * except the handler implementation names the bridge types.
 *
 * Two layouts exist:
 * - Java 9+ (BootBridgeInjector): java.lang.JvmMonitorBootBridge / JvmMonitorBootHandler
 *   defined in java.base, handler implementation BootProbeHandlerJ9 (renamed copy).
 * - Fallback (Java 8 and older, or injection failed): it.denzosoft.jvmmonitor.agent.boot.
 *   BootBridge / BootHandler appended to the bootstrap search path, handler implementation
 *   BootProbeHandler. BootProbeHandler is loaded only after the append, so the system
 *   class loader resolves its interface to the bootstrap copy by parent-first delegation
 *   (an earlier load would pick the agent jar copy and split class identity).
 */
final class BootBridgeAccess {

    /** Binary name of the bridge class that injected probe code must call. */
    final String bridgeName;
    final Class bridge;
    final Class handlerType;
    final Class handlerImpl;
    private final Method setHandler;
    /* Class files of bridge classes that are not readable as resources (null if they are) */
    private final String[] classNames;
    private final byte[][] classFiles;

    BootBridgeAccess(String bridgeName, Class bridge, Class handlerType, Class handlerImpl,
                     String[] classNames, byte[][] classFiles) throws NoSuchMethodException {
        this.bridgeName = bridgeName;
        this.bridge = bridge;
        this.handlerType = handlerType;
        this.handlerImpl = handlerImpl;
        this.classNames = classNames;
        this.classFiles = classFiles;
        this.setHandler = bridge.getMethod("setHandler", new Class[]{handlerType});
    }

    /** True if bridge and handler type are bootstrap classes and the handler implements it. */
    boolean isBootstrapBridge() {
        return bridge.getClassLoader() == null
                && handlerType.getClassLoader() == null
                && handlerType.isInterface()
                && handlerType.isAssignableFrom(handlerImpl);
    }

    void installHandler() throws Exception {
        Constructor c = handlerImpl.getDeclaredConstructor(new Class[0]);
        c.setAccessible(true);
        Object handler = c.newInstance(new Object[0]);
        Method warmUp = handlerImpl.getDeclaredMethod("warmUp", new Class[0]);
        warmUp.setAccessible(true);
        invoke(warmUp, handler, new Object[0]);
        invoke(setHandler, null, new Object[]{handler});
    }

    void clearHandler() throws Exception {
        invoke(setHandler, null, new Object[]{null});
    }

    /** True if the given loader resolves the bridge name to the installed bridge. */
    boolean canSee(ClassLoader loader) {
        if (loader == null) return bridge.getClassLoader() == null;
        try {
            return Class.forName(bridgeName, false, loader) == bridge;
        } catch (Throwable t) {
            return false;
        }
    }

    /** Make the bridge classes resolvable by Javassist when compiling probe code. */
    void addClassPath(ClassPool pool) {
        if (classFiles == null) return;
        for (int i = 0; i < classFiles.length; i++) {
            pool.appendClassPath(new ByteArrayClassPath(classNames[i], classFiles[i]));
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
