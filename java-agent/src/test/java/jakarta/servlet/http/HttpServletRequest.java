package jakarta.servlet.http;

/** Minimal test stub of the Servlet API (no container needed). */
public interface HttpServletRequest extends jakarta.servlet.ServletRequest {
    String getRequestURI();
    String getMethod();
}
