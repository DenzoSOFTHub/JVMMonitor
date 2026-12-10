package it.denzosoft.jvmmonitor.agent.instrument;

import it.denzosoft.jvmmonitor.agent.util.AgentLogger;
import javassist.ClassPool;
import javassist.CtClass;
import javassist.CtMethod;
import javassist.LoaderClassPath;
import javassist.NotFoundException;
import javassist.bytecode.AccessFlag;
import javassist.bytecode.ClassFile;

import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.IllegalClassFormatException;
import java.security.ProtectionDomain;
import java.util.*;
import java.util.concurrent.atomic.AtomicInteger;

/**
 * ClassFileTransformer that uses Javassist to inject timing/recording code
 * into target methods. Equivalent to the C agent's JVMTI MethodEntry/Exit.
 *
 * For each matching method, inserts:
 *   - At method start: InstrumentationRecorder.pushCounters() (start time + counters
 *     are kept in the recorder's per-thread frame stack, not in a local variable,
 *     because Javassist does not expose locals to addCatch code)
 *   - At normal exit: InstrumentationRecorder.recordMethodExit(...)
 *   - At exception exit: InstrumentationRecorder.recordMethodException(...), then rethrow
 *
 * Matching: a class matches a probe when it is the probe's target class or when one of
 * its superclasses / implemented interfaces (transitively) is. Most targets are
 * interfaces (java.sql.Statement, javax.sql.DataSource, javax.jms.*, ...), so the
 * concrete implementation classes are the ones that get instrumented.
 *
 * Classes whose defining loader cannot see InstrumentationRecorder (bootstrap and
 * platform classes such as java.io.FileInputStream, java.net.Socket, java.util.Timer,
 * ScheduledThreadPoolExecutor, the JDK HttpURLConnection implementation) get "bridge"
 * code instead: it calls the bootstrap bridge installed by BootBridgeInstaller
 * (java.lang.JvmMonitorBootBridge on Java 9+, it.denzosoft.jvmmonitor.agent.boot.BootBridge
 * on the bootstrap class path otherwise). If the bridge is not
 * available, those classes are skipped.
 */
public class ProbeTransformer implements ClassFileTransformer {

    private static final String RECORDER_CLASS =
            "it.denzosoft.jvmmonitor.agent.instrument.InstrumentationRecorder";
    private static final String RECORDER = RECORDER_CLASS + ".";

    /* Packages never matched through the type hierarchy (only by exact target name) */
    private static final String[] HIERARCHY_SKIP_PREFIXES = {
        "java/", "javax/", "jakarta/", "jdk/", "sun/", "com/sun/proxy/", "org/ietf/", "org/w3c/", "org/xml/"
    };
    /* Packages never instrumented at all */
    private static final String[] SKIP_PREFIXES = {
        "it/denzosoft/jvmmonitor/agent/", "javassist/"
    };

    private static final int MAX_HIERARCHY_DEPTH = 32;
    private static final int MAX_CACHE_PER_LOADER = 20000;
    private static final String[] NO_TARGETS = new String[0];

    private final Set activeProbes;          /* probe names: "jdbc", "http", etc. */
    private final Set targetClasses;         /* internal class names to intercept */
    private final Set appPackages;           /* application packages for spring probe */
    private final Set targetMethodNameSet;   /* target method names */
    private final byte[][] targetMethodNames;/* same names as UTF-8 bytes, for the constant pool pre-filter */
    private final AtomicInteger transformedCount = new AtomicInteger();

    /* loader -> Boolean: can the loader see InstrumentationRecorder (the agent's copy)? */
    private final Map recorderVisibility = new WeakHashMap();
    /* loader -> Map(internal type name -> String[] target internal names it is or extends) */
    private final Map hierarchyCache = new WeakHashMap();
    /* loader -> Set(internal class names transformed by this transformer) */
    private final Map transformedClasses = new WeakHashMap();
    /* internal names of bootstrap classes transformed by this transformer */
    private final Set bootTransformedClasses = new HashSet();

    public ProbeTransformer(Set activeProbes, Set appPackages) {
        this.activeProbes = activeProbes;
        this.appPackages = appPackages != null ? appPackages : new HashSet();
        this.targetClasses = ProbeRegistry.getTargetClassNames(activeProbes);

        Set names = ProbeRegistry.getTargetMethodNames(activeProbes);
        this.targetMethodNameSet = names;
        List bytes = new ArrayList();
        Iterator it = names.iterator();
        while (it.hasNext()) {
            try {
                bytes.add(((String) it.next()).getBytes("UTF-8"));
            } catch (java.io.UnsupportedEncodingException e) { /* UTF-8 always supported */ }
        }
        this.targetMethodNames = (byte[][]) bytes.toArray(new byte[bytes.size()][]);

        AgentLogger.info("ProbeTransformer initialized: probes=" + activeProbes +
                ", targets=" + targetClasses.size() + " classes" +
                (appPackages != null ? ", packages=" + appPackages : ""));
    }

    public byte[] transform(ClassLoader loader, String className, Class classBeingRedefined,
                            ProtectionDomain protectionDomain, byte[] classfileBuffer)
            throws IllegalClassFormatException {
        /* The transformer reads class files (RandomAccessFile/FileInputStream): never record that */
        BootBridgeInstaller.suppress();
        try {
            return doTransform(loader, className, classfileBuffer);
        } catch (Throwable t) {
            /* A transformer must never break class loading */
            AgentLogger.debug("Transform failed for " + className + ": " + t);
            return null;
        } finally {
            BootBridgeInstaller.unsuppress();
        }
    }

    private byte[] doTransform(ClassLoader loader, String className, byte[] classfileBuffer)
            throws Exception {
        if (className == null || classfileBuffer == null) return null;
        /* Bootstrap classes can only be instrumented through the bootstrap bridge */
        if (loader == null && !BootBridgeInstaller.isAvailable()) return null;
        if (startsWithAny(className, SKIP_PREFIXES)) return null;

        boolean isExactTarget = targetClasses.contains(className);

        /* Check if this class matches application packages (spring probe) */
        boolean isAppClass = false;
        if (activeProbes.contains("spring")) {
            String dotName = className.replace('/', '.');
            Iterator it = appPackages.iterator();
            while (it.hasNext()) {
                String pkg = (String) it.next();
                if (dotName.startsWith(pkg)) {
                    isAppClass = true;
                    break;
                }
            }
        }

        /* Hierarchy candidate: the constant pool mentions a target method name */
        boolean hierarchyCandidate = !isExactTarget
                && targetMethodNames.length > 0
                && !startsWithAny(className, HIERARCHY_SKIP_PREFIXES)
                && constantPoolContainsAny(classfileBuffer, targetMethodNames);

        if (!isExactTarget && !isAppClass && !hierarchyCandidate) return null;

        /* Injected code calls InstrumentationRecorder: the loader must resolve it to our class.
         * Otherwise (bootstrap/platform/isolated loaders) use the bootstrap bridge. */
        boolean bridgeMode = false;
        if (loader == null || !canSeeRecorder(loader)) {
            if (!BootBridgeInstaller.canSeeBridge(loader)) return null;
            bridgeMode = true;
        }

        /* Create a fresh ClassPool per transform to prevent classloader leaks.
         * A shared ClassPool accumulates LoaderClassPath entries, holding
         * references to every classloader seen — preventing GC and causing
         * metaspace exhaustion in long-running applications. */
        ClassPool pool = new ClassPool(true);
        if (loader != null) pool.insertClassPath(new LoaderClassPath(loader));
        /* appendSystemPath() uses the thread context loader on Java 9+, which is null on
         * threads started by a dynamic attach: also search the agent's own loader (JDK
         * classes, InstrumentationRecorder, BootBridge) */
        pool.appendClassPath(new LoaderClassPath(ProbeTransformer.class.getClassLoader()));
        /* A bridge injected into java.base exists only in memory, not as a class resource */
        if (bridgeMode) BootBridgeInstaller.addBridgeClassPath(pool);

        String dotClassName = className.replace('/', '.');
        CtClass cc = pool.makeClass(new java.io.ByteArrayInputStream(classfileBuffer));
        try {
            /* Skip interfaces and annotations — no concrete methods to instrument */
            if (javassist.Modifier.isInterface(cc.getModifiers())) return null;

            /* Collect the probe targets this class is or extends/implements */
            Set matchedTargets = new HashSet();
            if (isExactTarget) matchedTargets.add(className);
            if (isExactTarget || hierarchyCandidate) {
                if (!isExactTarget && !declaresAnyTargetMethod(cc)) {
                    /* name only referenced, not declared: nothing to instrument via probes */
                } else {
                    ClassFile cf = cc.getClassFile();
                    Map cache = cacheFor(loader);
                    addTargetsOf(cf.getSuperclass(), pool, cache, matchedTargets, 0);
                    String[] itfs = cf.getInterfaces();
                    for (int i = 0; i < itfs.length; i++) {
                        addTargetsOf(itfs[i], pool, cache, matchedTargets, 0);
                    }
                }
            }

            if (matchedTargets.isEmpty() && !isAppClass) return null;

            Set done = new HashSet(); /* name+descriptor of methods already instrumented */
            boolean modified = false;

            if (!matchedTargets.isEmpty()) {
                List probes = ProbeRegistry.getProbesForClasses(matchedTargets, activeProbes);
                for (int i = 0; i < probes.size(); i++) {
                    ProbeDefinition pd = (ProbeDefinition) probes.get(i);
                    modified |= instrumentMethod(cc, pd.methodName, pd.eventType,
                            pd.contextExpr, dotClassName, done, bridgeMode);
                }
            }

            if (isAppClass) {
                /* Instrument all public methods for application classes (spring probe) */
                CtMethod[] methods = cc.getDeclaredMethods();
                for (int m = 0; m < methods.length; m++) {
                    int mod = methods[m].getModifiers();
                    if (javassist.Modifier.isPublic(mod)
                        && !javassist.Modifier.isAbstract(mod)
                        && !javassist.Modifier.isNative(mod)
                        && !isBridgeOrSynthetic(methods[m])
                        && !done.contains(key(methods[m]))) {
                        if (instrumentMethodDirect(methods[m], ProbeRegistry.TYPE_METHOD_EXIT,
                                "\"\"", dotClassName, bridgeMode)) {
                            done.add(key(methods[m]));
                            modified = true;
                        }
                    }
                }
            }

            if (modified) {
                byte[] result = cc.toBytecode();
                transformedCount.incrementAndGet();
                recordTransformed(loader, className);
                AgentLogger.debug("Instrumented: " + dotClassName);
                return result;
            }
            return null;
        } finally {
            cc.detach();
        }
    }

    /**
     * Add to 'out' every probe target that typeName (dotted, as returned by Javassist)
     * is or extends/implements. Results are cached per loader. Supertypes that cannot be
     * resolved are ignored.
     */
    private void addTargetsOf(String typeName, ClassPool pool, Map cache, Set out, int depth) {
        String[] found = resolveTargets(typeName, pool, cache, depth);
        for (int i = 0; i < found.length; i++) out.add(found[i]);
    }

    private String[] resolveTargets(String typeName, ClassPool pool, Map cache, int depth) {
        if (typeName == null || "java.lang.Object".equals(typeName) || depth > MAX_HIERARCHY_DEPTH) {
            return NO_TARGETS;
        }
        String internal = typeName.replace('.', '/');
        synchronized (cache) {
            String[] cached = (String[]) cache.get(internal);
            if (cached != null) return cached;
        }

        Set result = new HashSet();
        if (targetClasses.contains(internal)) result.add(internal);
        try {
            CtClass sc = pool.get(typeName);
            ClassFile cf = sc.getClassFile2();
            if (cf != null) {
                String sup = cf.getSuperclass();
                if (!typeName.equals(sup)) addTargetsOf(sup, pool, cache, result, depth + 1);
                String[] itfs = cf.getInterfaces();
                for (int i = 0; i < itfs.length; i++) {
                    addTargetsOf(itfs[i], pool, cache, result, depth + 1);
                }
            }
        } catch (NotFoundException e) {
            /* supertype not visible from this loader: ignore */
        } catch (RuntimeException e) {
            /* malformed class file or similar: ignore */
        }

        String[] arr = result.isEmpty() ? NO_TARGETS : (String[]) result.toArray(new String[result.size()]);
        synchronized (cache) {
            if (cache.size() >= MAX_CACHE_PER_LOADER) cache.clear();
            cache.put(internal, arr);
        }
        return arr;
    }

    private Map cacheFor(ClassLoader loader) {
        synchronized (hierarchyCache) {
            Map m = (Map) hierarchyCache.get(loader);
            if (m == null) {
                m = new HashMap();
                hierarchyCache.put(loader, m);
            }
            return m;
        }
    }

    private boolean declaresAnyTargetMethod(CtClass cc) {
        CtMethod[] methods = cc.getDeclaredMethods();
        for (int i = 0; i < methods.length; i++) {
            if (targetMethodNameSet.contains(methods[i].getName())) return true;
        }
        return false;
    }

    /** True if the loader resolves InstrumentationRecorder to the class used by this agent. */
    private boolean canSeeRecorder(ClassLoader loader) {
        synchronized (recorderVisibility) {
            Boolean b = (Boolean) recorderVisibility.get(loader);
            if (b != null) return b.booleanValue();
        }
        boolean visible;
        try {
            visible = Class.forName(RECORDER_CLASS, false, loader) == InstrumentationRecorder.class;
        } catch (Throwable t) {
            visible = false;
        }
        synchronized (recorderVisibility) {
            recorderVisibility.put(loader, Boolean.valueOf(visible));
        }
        if (!visible) {
            AgentLogger.debug("Class loader cannot see the agent recorder, its classes are skipped: " + loader);
        }
        return visible;
    }

    private void recordTransformed(ClassLoader loader, String className) {
        synchronized (transformedClasses) {
            if (loader == null) {
                bootTransformedClasses.add(className);
                return;
            }
            Set s = (Set) transformedClasses.get(loader);
            if (s == null) {
                s = new HashSet();
                transformedClasses.put(loader, s);
            }
            s.add(className);
        }
    }

    /**
     * Select, among the given loaded classes, those this transformer has instrumented.
     * Used to restore the original bytecode (retransform) after the transformer is removed.
     */
    public List findTransformedClasses(Class[] loaded) {
        List result = new ArrayList();
        synchronized (transformedClasses) {
            if (transformedClasses.isEmpty() && bootTransformedClasses.isEmpty()) return result;
            for (int i = 0; i < loaded.length; i++) {
                Class c = loaded[i];
                ClassLoader l;
                try {
                    l = c.getClassLoader();
                } catch (Throwable t) {
                    continue;
                }
                Set s = l == null ? bootTransformedClasses : (Set) transformedClasses.get(l);
                if (s != null && s.contains(c.getName().replace('.', '/'))) result.add(c);
            }
        }
        return result;
    }

    private boolean instrumentMethod(CtClass cc, String methodName, int eventType,
                                      String contextExpr, String className, Set done,
                                      boolean bridgeMode) {
        CtMethod[] methods = cc.getDeclaredMethods();
        boolean found = false;
        for (int i = 0; i < methods.length; i++) {
            if (methodName == null || methods[i].getName().equals(methodName)) {
                int mod = methods[i].getModifiers();
                if (javassist.Modifier.isAbstract(mod) || javassist.Modifier.isNative(mod)) continue;
                if (isBridgeOrSynthetic(methods[i])) continue;
                String k = key(methods[i]);
                if (done.contains(k)) continue;
                /* Context expressions using $1 need at least one parameter: leave the
                 * method to a later probe (e.g. PreparedStatement.execute()) */
                if (contextExpr != null && contextExpr.indexOf("$1") >= 0
                        && paramCount(methods[i]) == 0) continue;
                if (instrumentMethodDirect(methods[i], eventType, contextExpr, className, bridgeMode)) {
                    done.add(k);
                    found = true;
                }
            }
        }
        return found;
    }

    private static int paramCount(CtMethod m) {
        return javassist.bytecode.Descriptor.numOfParameters(m.getSignature());
    }

    /**
     * Instrument one method. Returns false (method untouched) if the exit code cannot be
     * compiled. A failure after the method was partially modified throws, which aborts
     * the transformation of the whole class (never leave unbalanced push/pop calls).
     */
    private boolean instrumentMethodDirect(CtMethod method, int eventType,
                                            String contextExpr, String className,
                                            boolean bridgeMode) {
        String mName = method.getName();
        String ctxExpr = (contextExpr != null && contextExpr.length() > 0) ? contextExpr : "\"\"";
        String cls = "\"" + escapeJava(className) + "\"";
        String mth = "\"" + escapeJava(mName) + "\"";
        if (bridgeMode) return instrumentViaBridge(method, eventType, ctxExpr, cls, mth, className);

        /* Normal exit — the context expression is evaluated only while recording */
        String exitCode = "{"
                + "String _jvmmon_ctx = \"\";"
                + "if (" + RECORDER + "isRecording()) {"
                + "  try { _jvmmon_ctx = \"\" + " + ctxExpr + "; } catch (Throwable _jvmmon_e) {}"
                + "}"
                + RECORDER + "recordMethodExit(" + eventType + ", " + cls + ", " + mth
                + ", _jvmmon_ctx, $args, ($w)$_);"
                + "}";
        try {
            method.insertAfter(exitCode);
        } catch (Exception e) {
            AgentLogger.debug("Instrument failed: " + className + "." + mName + ": " + e.getMessage());
            return false;
        }

        try {
            /* Exception exit: record, then rethrow the original throwable */
            String catchCode = "{"
                    + RECORDER + "recordMethodException(" + eventType + ", " + cls + ", " + mth
                    + ", $e.getClass().getName(), $args);"
                    + "throw $e;"
                    + "}";
            method.addCatch(catchCode,
                    method.getDeclaringClass().getClassPool().get("java.lang.Throwable"), "$e");

            /* Entry: push start time + resource counters */
            method.insertBefore(RECORDER + "pushCounters();");
        } catch (Exception e) {
            throw new IllegalStateException("partial instrumentation of " + className + "." + mName
                    + ": " + e.getMessage());
        }
        return true;
    }

    /**
     * Bridge variant of instrumentMethodDirect for classes that cannot see the recorder:
     * the injected code calls the bootstrap bridge, whose handler forwards to
     * the recorder. Same failure semantics as instrumentMethodDirect.
     */
    private boolean instrumentViaBridge(CtMethod method, int eventType, String ctxExpr,
                                        String cls, String mth, String className) {
        String bridge = BootBridgeInstaller.bridgeClassName() + ".";
        String exitCode = "{"
                + "String _jvmmon_ctx = \"\";"
                + "if (" + bridge + "captures(" + eventType + ")) {"
                + "  try { _jvmmon_ctx = \"\" + " + ctxExpr + "; } catch (Throwable _jvmmon_e) {}"
                + "}"
                + bridge + "exit(" + eventType + ", " + cls + ", " + mth
                + ", _jvmmon_ctx, $args, ($w)$_);"
                + "}";
        try {
            method.insertAfter(exitCode);
        } catch (Exception e) {
            AgentLogger.debug("Instrument failed: " + className + "." + method.getName() + ": " + e.getMessage());
            return false;
        }
        try {
            String catchCode = "{"
                    + bridge + "exception(" + eventType + ", " + cls + ", " + mth + ", $e, $args);"
                    + "throw $e;"
                    + "}";
            method.addCatch(catchCode,
                    method.getDeclaringClass().getClassPool().get("java.lang.Throwable"), "$e");
            method.insertBefore(bridge + "enter(" + eventType + ");");
        } catch (Exception e) {
            throw new IllegalStateException("partial instrumentation of " + className + "." + method.getName()
                    + ": " + e.getMessage());
        }
        return true;
    }

    public int getTransformedCount() {
        return transformedCount.get();
    }

    private static String key(CtMethod m) {
        return m.getName() + m.getSignature();
    }

    private static boolean isBridgeOrSynthetic(CtMethod m) {
        int flags = m.getMethodInfo2().getAccessFlags();
        return (flags & (AccessFlag.BRIDGE | AccessFlag.SYNTHETIC)) != 0;
    }

    private static boolean startsWithAny(String s, String[] prefixes) {
        for (int i = 0; i < prefixes.length; i++) {
            if (s.startsWith(prefixes[i])) return true;
        }
        return false;
    }

    /**
     * Cheap pre-filter: does the class file constant pool contain a UTF-8 entry equal to
     * one of the given names? Returns true when unsure (unknown tag, malformed data).
     */
    static boolean constantPoolContainsAny(byte[] b, byte[][] names) {
        try {
            if (b.length < 10) return true;
            int count = ((b[8] & 0xFF) << 8) | (b[9] & 0xFF);
            int p = 10;
            for (int i = 1; i < count; i++) {
                int tag = b[p] & 0xFF;
                switch (tag) {
                    case 1: { /* Utf8 */
                        int len = ((b[p + 1] & 0xFF) << 8) | (b[p + 2] & 0xFF);
                        int start = p + 3;
                        for (int n = 0; n < names.length; n++) {
                            byte[] name = names[n];
                            if (name.length != len) continue;
                            int j = 0;
                            while (j < len && b[start + j] == name[j]) j++;
                            if (j == len) return true;
                        }
                        p = start + len;
                        break;
                    }
                    case 3: case 4: /* Integer, Float */
                        p += 5; break;
                    case 5: case 6: /* Long, Double take two slots */
                        p += 9; i++; break;
                    case 7: case 8: case 16: case 19: case 20: /* Class, String, MethodType, Module, Package */
                        p += 3; break;
                    case 9: case 10: case 11: case 12: case 17: case 18: /* refs, NameAndType, Dynamic, InvokeDynamic */
                        p += 5; break;
                    case 15: /* MethodHandle */
                        p += 4; break;
                    default:
                        return true;
                }
            }
            return false;
        } catch (RuntimeException e) {
            return true;
        }
    }

    private static String escapeJava(String s) {
        if (s == null) return "";
        return s.replace("\\", "\\\\").replace("\"", "\\\"");
    }
}
