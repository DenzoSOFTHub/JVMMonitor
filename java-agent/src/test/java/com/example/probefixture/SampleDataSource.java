package com.example.probefixture;

import java.io.PrintWriter;
import java.sql.Connection;
import java.sql.SQLException;
import java.util.logging.Logger;

/** Test fixture: implements a probe target interface (javax.sql.DataSource). */
public class SampleDataSource extends AbstractSampleDataSource {

    public Connection getConnection() throws SQLException {
        return null;
    }

    public Connection getConnection(String user, String password) throws SQLException {
        throw new SQLException("denied");
    }

    public PrintWriter getLogWriter() { return null; }
    public void setLogWriter(PrintWriter out) { }
    public void setLoginTimeout(int seconds) { }
    public int getLoginTimeout() { return 0; }
    public Logger getParentLogger() { return null; }
    public Object unwrap(Class iface) { return null; }
    public boolean isWrapperFor(Class iface) { return false; }
}
