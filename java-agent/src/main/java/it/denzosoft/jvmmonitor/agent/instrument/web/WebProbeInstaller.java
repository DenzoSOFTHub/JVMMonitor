package it.denzosoft.jvmmonitor.agent.instrument.web;

import it.denzosoft.jvmmonitor.agent.instrument.BootBridgeInstaller;
import it.denzosoft.jvmmonitor.agent.transport.MessageQueue;
import it.denzosoft.jvmmonitor.agent.util.AgentLogger;
import javassist.ClassPool;
import javassist.CtClass;
import javassist.CtMethod;
import javassist.LoaderClassPath;

import java.lang.instrument.ClassFileTransformer;
import java.lang.instrument.IllegalClassFormatException;
import java.lang.instrument.Instrumentation;
import java.security.ProtectionDomain;
import java.util.ArrayList;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.WeakHashMap;

/**
 * Installs the web probe by instrumenting ServletContext.addServlet or
 * by directly instrumenting HttpServlet.service to:
 * 1. Handle /jvmmonitor-beacon POST (receive user action data)
 * 2. Inject the beacon script into HTML responses
 *
 * The approach: intercept the Servlet's service() method.
 * Before the method runs, check if this is a beacon request.
 * After the method runs, if the response is HTML, append the script.
 */
public class WebProbeInstaller {

    private static volatile boolean installed = false;
    private static volatile HttpServletTransformer installedTransformer;
    private static volatile Instrumentation savedInstrumentation;

    public static void install(Instrumentation instrumentation, MessageQueue queue) {
        if (installed) return;
        installed = true;
        savedInstrumentation = instrumentation;

        UserActionTracker.init(queue);
        UserActionTracker.setEnabled(true);
        BeaconBridge.register();

        /* Cross-classloader beacon processing is handled via BeaconBridge, looked up
         * by the injected Servlet code through the system class loader and called
         * via reflection — no need for bootstrap classloader access. */

        /* Instrument the Servlet container to intercept beacon requests.
         * Strategy: transform the DispatcherServlet (Spring), FrameworkServlet,
         * or any HttpServlet subclass that handles requests.
         * Also install a transformer for future class loads. */
        installedTransformer = new HttpServletTransformer();
        instrumentation.addTransformer(installedTransformer, true);

        /* Retransform already loaded Servlet classes */
        Class[] loaded = instrumentation.getAllLoadedClasses();
        String[] targets = {
            "javax.servlet.http.HttpServlet",
            "jakarta.servlet.http.HttpServlet",
            "org.springframework.web.servlet.FrameworkServlet",
            "org.springframework.web.servlet.DispatcherServlet",
            "org.apache.catalina.core.ApplicationFilterChain"
        };
        for (int i = 0; i < loaded.length; i++) {
            String name = loaded[i].getName();
            for (int t = 0; t < targets.length; t++) {
                if (targets[t].equals(name)) {
                    if (instrumentation.isModifiableClass(loaded[i])) {
                        try {
                            instrumentation.retransformClasses(loaded[i]);
                            AgentLogger.info("WebProbe: retransformed " + name);
                        } catch (Throwable e) {
                            AgentLogger.debug("WebProbe: cannot retransform " + name + ": " + e);
                        }
                    }
                }
            }
        }

        AgentLogger.info("WebProbe installed — beacon endpoint: /jvmmonitor-beacon");
    }

    public static void uninstall() {
        UserActionTracker.setEnabled(false);
        BeaconBridge.unregister();
        if (installedTransformer != null && savedInstrumentation != null) {
            HttpServletTransformer removed = installedTransformer;
            installedTransformer = null;
            savedInstrumentation.removeTransformer(removed);
            /* Retransform the instrumented classes to restore their original bytecode */
            try {
                if (savedInstrumentation.isRetransformClassesSupported()) {
                    List classes = removed.findTransformedClasses(savedInstrumentation.getAllLoadedClasses());
                    for (int i = 0; i < classes.size(); i++) {
                        Class c = (Class) classes.get(i);
                        try {
                            savedInstrumentation.retransformClasses(new Class[]{c});
                        } catch (Throwable t) {
                            AgentLogger.debug("WebProbe: cannot restore " + c.getName() + ": " + t);
                        }
                    }
                }
            } catch (Throwable t) {
                AgentLogger.debug("WebProbe: restore failed: " + t);
            }
        }
        installed = false;
        AgentLogger.info("WebProbe uninstalled");
    }

    /**
     * Transformer that instruments HttpServlet.service() to:
     * 1. Intercept /jvmmonitor-beacon requests
     * 2. Inject beacon script into HTML responses
     */
    static class HttpServletTransformer implements ClassFileTransformer {

        /**
         * Code inserted at the start of the request entry point: a request whose URI ends
         * with /jvmmonitor-beacon (with or without a context path) is consumed here and
         * dispatched to the agent's BeaconBridge; any other request goes on untouched.
         * Never throws into the container: every step catches Throwable, and non-HTTP
         * request/response objects are ignored.
         */
        static String beaconHandlerCode(String servletPkg) {
            String req = servletPkg + ".servlet.http.HttpServletRequest";
            String res = servletPkg + ".servlet.http.HttpServletResponse";
            return "{"
                + "  if ($1 instanceof " + req + " && $2 instanceof " + res + ") {"
                + "    String _juri = null;"
                + "    try { _juri = ((" + req + ")$1).getRequestURI(); } catch (Throwable _t) { _juri = null; }"
                + "    if (_juri != null && _juri.endsWith(\"/jvmmonitor-beacon\")) {"
                + "      try {"
                + "        StringBuilder _sb = new StringBuilder();"
                + "        java.io.BufferedReader _br = ((" + req + ")$1).getReader();"
                + "        char[] _buf = new char[1024];"
                + "        int _n;"
                + "        while ((_n = _br.read(_buf)) > 0 && _sb.length() < 65536) _sb.append(_buf, 0, _n);"
                /* Reach the agent's BeaconBridge through the system class loader */
                + "        Class _bc = ClassLoader.getSystemClassLoader().loadClass(\""
                +            BeaconBridge.class.getName() + "\");"
                + "        _bc.getMethod(\"dispatch\", new Class[]{String.class})"
                + "           .invoke(null, new Object[]{_sb.toString()});"
                + "      } catch (Throwable _e) {"
                + "        System.err.println(\"[JVMMonitor] Beacon error: \" + _e);"
                + "      }"
                + "      try {"
                + "        ((" + res + ")$2).setStatus(204);"
                + "        ((" + res + ")$2).setHeader(\"Access-Control-Allow-Origin\", \"*\");"
                + "      } catch (Throwable _t) { }"
                + "      return;"
                + "    }"
                + "  }"
                + "}";
        }

        /* loader -> Set(internal class names instrumented by this transformer) */
        private final Map transformedClasses = new WeakHashMap();

        List findTransformedClasses(Class[] loaded) {
            List result = new ArrayList();
            synchronized (transformedClasses) {
                for (int i = 0; i < loaded.length; i++) {
                    ClassLoader l = loaded[i].getClassLoader();
                    if (l == null) continue;
                    Set s = (Set) transformedClasses.get(l);
                    if (s != null && s.contains(loaded[i].getName().replace('.', '/'))) result.add(loaded[i]);
                }
            }
            return result;
        }

        private void recordTransformed(ClassLoader loader, String className) {
            if (loader == null) return;
            synchronized (transformedClasses) {
                Set s = (Set) transformedClasses.get(loader);
                if (s == null) {
                    s = new HashSet();
                    transformedClasses.put(loader, s);
                }
                s.add(className);
            }
        }

        public byte[] transform(ClassLoader loader, String className, Class classBeingRedefined,
                                ProtectionDomain pd, byte[] classfileBuffer)
                throws IllegalClassFormatException {
            if (className == null || classfileBuffer == null) return null;
            if (!isTarget(className)) return null;
            /* Never record the transformer's own class file reads */
            BootBridgeInstaller.suppress();
            try {
                return doTransform(loader, className, classfileBuffer);
            } finally {
                BootBridgeInstaller.unsuppress();
            }
        }

        static boolean isTarget(String className) {
            /* Match ApplicationFilterChain.doFilter — this is the entry point
             * for every HTTP request in Tomcat/Jetty/Undertow.
             * Also match Spring's FrameworkServlet for broader coverage. */
            if (!"org/apache/catalina/core/ApplicationFilterChain".equals(className)
                && !"org/eclipse/jetty/servlet/ServletHandler$ChainEnd".equals(className)
                && !"io/undertow/servlet/handlers/FilterHandler$FilterChainImpl".equals(className)
                && !"javax/servlet/http/HttpServlet".equals(className)
                && !"jakarta/servlet/http/HttpServlet".equals(className)
                && !"org/springframework/web/servlet/FrameworkServlet".equals(className)) {
                return false;
            }
            return true;
        }

        private byte[] doTransform(ClassLoader loader, String className, byte[] classfileBuffer) {
            CtClass cc = null;
            try {
                /* Create a fresh ClassPool per transform to prevent classloader leaks.
                 * A shared ClassPool accumulates LoaderClassPath entries, holding
                 * references to every classloader seen — preventing GC and causing
                 * metaspace exhaustion in long-running applications. */
                ClassPool pool = new ClassPool(false);
                pool.appendSystemPath();
                if (loader != null) {
                    pool.appendClassPath(new LoaderClassPath(loader));
                }

                cc = pool.makeClass(new java.io.ByteArrayInputStream(classfileBuffer));

                boolean modified = false;
                /* Instrument every concrete service/doFilter-like method taking a Servlet
                 * request/response pair. HttpServlet has two service() overloads: both are
                 * instrumented, so a subclass overriding one of them is still covered. */
                CtMethod[] methods = cc.getDeclaredMethods();
                for (int i = 0; i < methods.length; i++) {
                    String mName = methods[i].getName();
                    if (!"service".equals(mName) && !"doService".equals(mName)
                        && !"doDispatch".equals(mName) && !"doFilter".equals(mName)
                        && !"internalDoFilter".equals(mName)) continue;
                    int mod = methods[i].getModifiers();
                    if (javassist.Modifier.isAbstract(mod) || javassist.Modifier.isNative(mod)) continue;
                    CtClass[] params = methods[i].getParameterTypes();
                    if (params.length < 2) continue;
                    String p0 = params[0].getName();
                    String p1 = params[1].getName();
                    if (!p0.endsWith("Request") || !p1.endsWith("Response")) continue;
                    /* Servlet namespace from the parameter types (javax vs jakarta): the
                     * class name alone does not tell (Tomcat 10, Spring 6 use jakarta) */
                    String servletPkg;
                    if (p0.startsWith("jakarta.servlet.")) servletPkg = "jakarta";
                    else if (p0.startsWith("javax.servlet.")) servletPkg = "javax";
                    else continue;

                    methods[i].insertBefore(beaconHandlerCode(servletPkg));
                    modified = true;
                    AgentLogger.info("WebProbe: instrumented " + className.replace('/', '.') + "." + mName + "()");
                }

                if (!modified) {
                    cc.detach();
                    return null;
                }
                byte[] result = cc.toBytecode();
                cc.detach();
                recordTransformed(loader, className);
                return result;
            } catch (Exception e) {
                if (cc != null) {
                    try { cc.detach(); } catch (Exception ignored) { /* best effort */ }
                }
                AgentLogger.debug("WebProbe: transform failed: " + e.getMessage());
            }
            return null;
        }
    }
}
