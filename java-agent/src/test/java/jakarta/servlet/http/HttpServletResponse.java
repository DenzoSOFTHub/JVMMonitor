package jakarta.servlet.http;

/** Minimal test stub of the Servlet API (no container needed). */
public interface HttpServletResponse extends jakarta.servlet.ServletResponse {
    void setStatus(int sc);
    void setHeader(String name, String value);
}
