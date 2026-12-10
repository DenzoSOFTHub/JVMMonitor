package javax.servlet.http;

/** Minimal test stub of the Servlet API (no container needed). */
public interface HttpServletRequest extends javax.servlet.ServletRequest {
    String getRequestURI();
    String getMethod();
}
