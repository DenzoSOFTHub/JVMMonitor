package it.denzosoft.jvmmonitor.agent.boot;

/**
 * Callback interface between {@link BootBridge} (bootstrap class loader) and the agent
 * recorder (system class loader). Lives in the bootstrap loader together with BootBridge
 * so that both loaders share one definition (renamed to java.lang.JvmMonitorBootHandler
 * on Java 9+).
 */
public interface BootHandler {

    /** True if the exit of the current outermost call of this event type will be recorded. */
    boolean captures(int eventType);

    /** Method entry. */
    void enter(int eventType);

    /** Normal method exit. */
    void exit(int eventType, String className, String methodName, String context,
              Object[] args, Object returnValue);

    /** Exceptional method exit. */
    void exception(int eventType, String className, String methodName, String exceptionClass,
                   Object[] args);
}
