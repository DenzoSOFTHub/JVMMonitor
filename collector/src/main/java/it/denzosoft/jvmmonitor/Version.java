package it.denzosoft.jvmmonitor;

/**
 * Single source of truth for the collector version shown in the GUI, CLI and generated files.
 * Keep in sync with collector/pom.xml.
 */
public final class Version {

    public static final String NUMBER = "1.3.0";

    /** "JVMMonitor v" + NUMBER */
    public static final String DISPLAY = "JVMMonitor v" + NUMBER;

    private Version() {
    }
}
