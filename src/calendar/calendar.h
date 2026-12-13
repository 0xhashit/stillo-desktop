/* stillo-calendar: events from online accounts for the top bar's calendar and event reminders. */
#pragma once

#include <gio/gio.h>
#include <libsoup/soup.h>

typedef struct {
    char *uid;       /* unique per occurrence */
    char *title, *location, *calendar, *color;
    gint64 start, end; /* Unix seconds. All-day events run from local midnight to local midnight. */
    gboolean all_day;
} StEvent;

#define ST_ERROR (st_error_quark())
GQuark st_error_quark(void);
enum { ST_ERROR_AUTH, ST_ERROR_HTTP, ST_ERROR_PARSE };

StEvent *st_event_new(const char *uid, const char *title, const char *location, const char *calendar,
                      const char *color, gint64 start, gint64 end, gboolean all_day);
void st_event_free(gpointer event);

/* Adds every occurrence of the VEVENTs in an iCalendar text that overlaps [from, to) to out. */
void st_ics_expand(const char *ics, const char *calendar, const char *color, gint64 from, gint64 to, GPtrArray *out);

/* Fetchers run in a worker thread. auth is a whole Authorization header value ("Bearer …" or "Basic …"); it is
 * sent to the account's own server only and never logged. They return the events, or NULL and an error. */
GPtrArray *st_fetch_caldav(SoupSession *session, const char *start_url, const char *fallback_url, const char *auth,
                           gint64 from, gint64 to, GError **error);
GPtrArray *st_fetch_graph(SoupSession *session, const char *graph_url, const char *auth, gint64 from, gint64 to,
                          GError **error);
