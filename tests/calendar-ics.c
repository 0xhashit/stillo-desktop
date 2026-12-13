/* stillo-calendar's iCalendar expansion: a weekly series with a skipped and a moved occurrence, an all-day
 * event, a UTC event, a floating event and a cancelled one. Runs under two TZ values (see meson.build). */
#include "calendar.h"

#include <stdio.h>
#include <stdlib.h>

static const char *ics =
    "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nPRODID:-//test//EN\r\n"
    "BEGIN:VTIMEZONE\r\nTZID:Europe/Berlin\r\n"
    "BEGIN:DAYLIGHT\r\nTZOFFSETFROM:+0100\r\nTZOFFSETTO:+0200\r\nTZNAME:CEST\r\nDTSTART:19700329T020000\r\n"
    "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=-1SU\r\nEND:DAYLIGHT\r\n"
    "BEGIN:STANDARD\r\nTZOFFSETFROM:+0200\r\nTZOFFSETTO:+0100\r\nTZNAME:CET\r\nDTSTART:19701025T030000\r\n"
    "RRULE:FREQ=YEARLY;BYMONTH=10;BYDAY=-1SU\r\nEND:STANDARD\r\nEND:VTIMEZONE\r\n"
    "BEGIN:VEVENT\r\nUID:weekly\r\nSUMMARY:Standup\r\nLOCATION:Room 4\r\n"
    "DTSTART;TZID=Europe/Berlin:20261207T100000\r\nDTEND;TZID=Europe/Berlin:20261207T103000\r\n"
    "RRULE:FREQ=WEEKLY;COUNT=4\r\nEXDATE;TZID=Europe/Berlin:20261214T100000\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:weekly\r\nSUMMARY:Standup (moved)\r\nRECURRENCE-ID;TZID=Europe/Berlin:20261221T100000\r\n"
    "DTSTART;TZID=Europe/Berlin:20261221T140000\r\nDTEND;TZID=Europe/Berlin:20261221T143000\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:holiday\r\nSUMMARY:Holidays\r\nDTSTART;VALUE=DATE:20261224\r\nDTEND;VALUE=DATE:20261226\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:utc\r\nSUMMARY:Call\r\nDTSTART:20261210T160000Z\r\nDURATION:PT1H\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:floating\r\nSUMMARY:Breakfast\r\nDTSTART:20261211T090000\r\nDTEND:20261211T093000\r\nEND:VEVENT\r\n"
    "BEGIN:VEVENT\r\nUID:gone\r\nSUMMARY:Cancelled\r\nSTATUS:CANCELLED\r\nDTSTART:20261212T090000Z\r\nEND:VEVENT\r\n"
    "END:VCALENDAR\r\n";

static int failures;

static gint64 utc(int y, int mo, int d, int h, int mi) {
    GDateTime *t = g_date_time_new_utc(y, mo, d, h, mi, 0);
    gint64 s = g_date_time_to_unix(t);
    g_date_time_unref(t);
    return s;
}

static gint64 local(int y, int mo, int d, int h, int mi) {
    GDateTime *t = g_date_time_new_local(y, mo, d, h, mi, 0);
    gint64 s = g_date_time_to_unix(t);
    g_date_time_unref(t);
    return s;
}

static void expect(GPtrArray *events, const char *title, gint64 start, gint64 end, gboolean all_day) {
    for (guint i = 0; i < events->len; i++) {
        StEvent *e = g_ptr_array_index(events, i);
        if (g_str_equal(e->title, title) && e->start == start) {
            if (e->end != end || e->all_day != all_day) {
                printf("FAIL %s: end %" G_GINT64_FORMAT " (want %" G_GINT64_FORMAT ") all_day %d\n", title, e->end, end, e->all_day);
                failures++;
            }
            return;
        }
    }
    printf("FAIL missing %s at %" G_GINT64_FORMAT "\n", title, start);
    failures++;
}

int main(void) {
    GPtrArray *events = g_ptr_array_new_with_free_func(st_event_free);
    st_ics_expand(ics, "Work", "#336699", utc(2026, 11, 1, 0, 0), utc(2027, 2, 1, 0, 0), events);
    for (guint i = 0; i < events->len; i++) {
        StEvent *e = g_ptr_array_index(events, i);
        printf("  %-16s %" G_GINT64_FORMAT " %" G_GINT64_FORMAT " %d %s\n", e->title, e->start, e->end, e->all_day, e->uid);
    }
    expect(events, "Standup", utc(2026, 12, 7, 9, 0), utc(2026, 12, 7, 9, 30), FALSE);
    expect(events, "Standup", utc(2026, 12, 28, 9, 0), utc(2026, 12, 28, 9, 30), FALSE);
    expect(events, "Standup (moved)", utc(2026, 12, 21, 13, 0), utc(2026, 12, 21, 13, 30), FALSE);
    expect(events, "Holidays", local(2026, 12, 24, 0, 0), local(2026, 12, 26, 0, 0), TRUE);
    expect(events, "Call", utc(2026, 12, 10, 16, 0), utc(2026, 12, 10, 17, 0), FALSE);
    expect(events, "Breakfast", local(2026, 12, 11, 9, 0), local(2026, 12, 11, 9, 30), FALSE);
    if (events->len != 6) {
        printf("FAIL %u events, want 6 (no 14 Dec occurrence, no cancelled event)\n", events->len);
        failures++;
    }
    /* A narrow window keeps only what overlaps it. */
    GPtrArray *some = g_ptr_array_new_with_free_func(st_event_free);
    st_ics_expand(ics, "Work", NULL, utc(2026, 12, 10, 0, 0), utc(2026, 12, 11, 0, 0), some);
    if (some->len != 1) {
        printf("FAIL narrow window: %u events, want 1\n", some->len);
        failures++;
    }
    g_ptr_array_unref(some);
    g_ptr_array_unref(events);
    printf(failures ? "%d failures\n" : "ok\n", failures);
    return failures ? 1 : 0;
}
