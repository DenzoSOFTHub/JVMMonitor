package com.example.probefixture;

import java.sql.Connection;
import java.sql.SQLException;

/** Test fixture: nested probe calls of the same type (folded into one event by the bridge handler). */
public class NestedDataSource extends SampleDataSource {

    public Connection getConnection() throws SQLException {
        try {
            Thread.sleep(30);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        return getConnection("user", "secret");
    }

    public Connection getConnection(String user, String password) throws SQLException {
        if (user == null) throw new SQLException("no user");
        return null;
    }
}
