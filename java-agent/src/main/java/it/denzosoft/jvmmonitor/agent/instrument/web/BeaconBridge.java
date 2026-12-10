package it.denzosoft.jvmmonitor.agent.instrument.web;

/**
 * Cross-classloader entry point for beacon processing.
 *
 * The injected Servlet code (running in the webapp classloader, which usually cannot
 * see the agent classes directly) looks this class up through the system class loader
 * (the loader of the agent jar, both for -javaagent and for dynamic attach) and invokes
 * the static dispatch(String) method via reflection.
 *
 * Earlier versions stored a BeaconBridge instance in System.getProperties(); a non-String
 * value there breaks Properties.store()/list() in host applications, so the bridge now
 * keeps its state in a static field instead.
 */
public class BeaconBridge {

    private static volatile boolean registered;

    /** Enable beacon dispatching. */
    public static void register() {
        registered = true;
    }

    /** Disable beacon dispatching. */
    public static void unregister() {
        registered = false;
    }

    public static boolean isRegistered() {
        return registered;
    }

    /**
     * Called via reflection from the injected Servlet code.
     * @param json the beacon JSON payload
     */
    public static void dispatch(String json) {
        if (!registered) return;
        try {
            UserActionTracker.processBeacon(json);
        } catch (Throwable t) {
            /* never propagate into the host application */
        }
    }
}
