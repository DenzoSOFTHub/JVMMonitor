package com.example.probefixture;

/** Test fixture instrumented by ProbeTransformerTest (application package / spring probe). */
public class SampleService {

    public int compute(int x) {
        if (x < 0) throw new IllegalArgumentException("negative");
        return x * 2;
    }

    public void run() {
        /* no-op */
    }

    public static String twice(String s) {
        return s + s;
    }
}
