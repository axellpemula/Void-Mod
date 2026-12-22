package com.aide.imgui;

import java.util.GregorianCalendar;
import java.util.Locale;
import java.util.TimeZone;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/** Parse ISO-8601 timestamps from the panel and PostgreSQL without API-26 java.time. */
final class LicenseTime {
    private static final Pattern TIMESTAMP = Pattern.compile(
            "^(\\d{4})-(\\d{2})-(\\d{2})[Tt ](\\d{2}):(\\d{2}):(\\d{2})" +
            "(?:\\.(\\d{1,9}))?([Zz]|[+-]\\d{2}(?::?\\d{2})?)$");

    static long parse(String value) throws Exception {
        if (value == null) throw new Exception("invalid_time");
        Matcher m = TIMESTAMP.matcher(value);
        if (!m.matches()) throw new Exception("invalid_time");
        try {
            int year = Integer.parseInt(m.group(1));
            int month = Integer.parseInt(m.group(2));
            int day = Integer.parseInt(m.group(3));
            int hour = Integer.parseInt(m.group(4));
            int minute = Integer.parseInt(m.group(5));
            int second = Integer.parseInt(m.group(6));
            String fraction = m.group(7);
            int millis = fraction == null ? 0 : Integer.parseInt((fraction + "000").substring(0, 3));
            String zone = m.group(8).toUpperCase(Locale.ROOT);
            int offsetMinutes = 0;
            if (!zone.equals("Z")) {
                String digits = zone.substring(1).replace(":", "");
                int offsetHours = Integer.parseInt(digits.substring(0, 2));
                int offsetPart = digits.length() == 4 ? Integer.parseInt(digits.substring(2)) : 0;
                if (offsetHours > 23 || offsetPart > 59) throw new IllegalArgumentException();
                offsetMinutes = (offsetHours * 60 + offsetPart) * (zone.charAt(0) == '-' ? -1 : 1);
            }
            GregorianCalendar calendar = new GregorianCalendar(TimeZone.getTimeZone("UTC"), Locale.US);
            calendar.clear();
            calendar.setLenient(false);
            calendar.set(year, month - 1, day, hour, minute, second);
            calendar.set(GregorianCalendar.MILLISECOND, millis);
            return calendar.getTimeInMillis() - offsetMinutes * 60_000L;
        } catch (RuntimeException ex) {
            throw new Exception("invalid_time");
        }
    }

    private LicenseTime() {}
}
