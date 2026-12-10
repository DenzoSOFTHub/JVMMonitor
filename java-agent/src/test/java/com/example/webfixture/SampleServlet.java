package com.example.webfixture;

import javax.servlet.http.HttpServlet;
import javax.servlet.http.HttpServletRequest;
import javax.servlet.http.HttpServletResponse;

/** Test fixture: an application servlet (javax namespace). */
public class SampleServlet extends HttpServlet {

    public static volatile int gets;

    protected void doGet(HttpServletRequest req, HttpServletResponse resp) {
        gets++;
        resp.setStatus(200);
    }
}
