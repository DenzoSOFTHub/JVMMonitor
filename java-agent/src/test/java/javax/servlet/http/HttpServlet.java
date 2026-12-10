package javax.servlet.http;

import javax.servlet.ServletRequest;
import javax.servlet.ServletResponse;

import java.io.IOException;

/** Minimal test stub of HttpServlet with the real dispatch structure (no container needed). */
public abstract class HttpServlet {

    protected void doGet(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        resp.setStatus(405);
    }

    protected void service(HttpServletRequest req, HttpServletResponse resp) throws IOException {
        if ("GET".equals(req.getMethod())) {
            doGet(req, resp);
        } else {
            resp.setStatus(405);
        }
    }

    public void service(ServletRequest req, ServletResponse res) throws IOException {
        service((HttpServletRequest) req, (HttpServletResponse) res);
    }
}
