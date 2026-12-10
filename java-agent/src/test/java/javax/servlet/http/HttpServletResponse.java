package javax.servlet.http;

/** Minimal test stub of the Servlet API (no container needed). */
public interface HttpServletResponse extends javax.servlet.ServletResponse {
    void setStatus(int sc);
    void setHeader(String name, String value);
}
