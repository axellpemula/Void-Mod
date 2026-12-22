package com.aide.imgui;

import java.time.Instant;

public final class LicenseTimeTest {
    private static void check(String timestamp, String expected) throws Exception {
        long actual = LicenseTime.parse(timestamp);
        if (actual != Instant.parse(expected).toEpochMilli()) {
            throw new AssertionError(timestamp + " parsed as " + actual);
        }
    }

    private static void reject(String timestamp) throws Exception {
        try {
            LicenseTime.parse(timestamp);
            throw new AssertionError("Accepted invalid timestamp: " + timestamp);
        } catch (Exception expected) {
            if (!"invalid_time".equals(expected.getMessage())) throw expected;
        }
    }

    public static void main(String[] args) throws Exception {
        check("2026-12-21T10:20:30.123Z", "2026-12-21T10:20:30.123Z");
        check("2026-12-21T10:20:30+00:00", "2026-12-21T10:20:30Z");
        check("2026-12-21T17:20:30.123456+07:00", "2026-12-21T10:20:30.123Z");
        check("2026-12-21T05:20:30.1-05", "2026-12-21T10:20:30.100Z");
        check("2026-12-21 10:20:30.000000+0000", "2026-12-21T10:20:30Z");
        reject("2026-12-21T10:20:30");
        reject("2026-02-30T10:20:30Z");
        reject("2026-12-21T10:20:30+24:00");
        reject("2026-12-21T10:20:30.1234567890Z");
        System.out.println("LicenseTime tests passed");
    }
}
