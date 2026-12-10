package com.example.webfixture;

import jakarta.servlet.http.HttpServlet;
import jakarta.servlet.http.HttpServletRequest;
import jakarta.servlet.http.HttpServletResponse;

/** Test fixture: an application servlet (jakarta namespace). */
public class JakartaSampleServlet extends HttpServlet {

    public static volatile int gets;

    protected void doGet(HttpServletRequest req, HttpServletResponse resp) {
        gets++;
        resp.setStatus(200);
    }
}
