# Calendar sync and event reminders

Settings → Accounts adds Google and Microsoft 365 accounts. Their events appear in the top bar's calendar (the clock's
notification center): a dot under each day that has events, and clicking a day opens that day's list below the month.
Clicking the day again folds the list away. A notification pops up before each timed event. Settings → Accounts →
Calendar → Event reminders sets how long before (off, at the start, 5 minutes to 1 day; key
`org.stillo.desktop calendar-reminder-minutes`, default 10). All-day events get no reminder.

## How it fits together

| Piece | Where | What it does |
|---|---|---|
| `stillo-calendar` | `src/calendar/calendar.c`, `sources.c` | Session service `org.stillo.Calendar1`, D-Bus activated. Lists GNOME Online Accounts, syncs every 15 minutes, after resume and when accounts change, serves events, sends reminders. |
| `stillo-online-accounts` | `src/calendar/online-accounts.c` | Short-lived GTK 4 helper that shows GNOME Online Accounts' own sign-in dialog (`add google`, `add ms_graph`, `refresh <id>`). |
| Shell | `src/shell/calendar-events.c`, `notification-center.c` | Asks for the events of the month on show; starts the service at login so reminders run. |
| Settings | `src/settings/accounts.c` | Online Accounts card (account rows, calendar switch, remove, sign in again, add) and the reminder choice. |

Sign-in goes through GNOME Online Accounts (GOA). It brings Google's and Microsoft's verified app registrations, opens the
browser for the provider's own sign-in and keeps tokens in the keyring through libsecret. `stillo-calendar` asks GOA for a
short-lived access token before each sync, sends it only to the account's server and wipes it after use. Tokens and
passwords are never written to disk or logged.

Events are read directly: Google through CalDAV (principal `…/caldav/v2/<email>/user`, every calendar in its home set,
`calendar-query` with a time range, recurrences expanded with libical), Microsoft 365 through Graph
(`/me/calendars` and `calendarView`, which expands recurrences on the server). Other GOA accounts with a CalDAV calendar
(Nextcloud, generic CalDAV) are read the same way. The service keeps the last events when a sync fails, so an offline
laptop still shows them.

## Why not evolution-data-server

EDS would bring about 28 MB plus WebKitGTK and several always-running daemons, and Microsoft 365 calendars through it
need evolution-ews, which on Arch depends on the whole Evolution mail app. GOA alone is about 2 MB and reuses the
GTK 4 and libadwaita that GNOME apps already pull in. All of this is the optional `stillo-calendar` package; the desktop
package does not depend on GOA.

## Tests

- `test-calendar-ics` (Meson, two time zones): recurring series with EXDATE and a moved occurrence, all-day, UTC,
  floating and cancelled events.
- Lab: `STILLO_CALENDAR_ACCOUNTS=<keyfile>` replaces GOA with fixed accounts (`kind=google|ms_graph|caldav`, `url`,
  `auth`) so the service, the calendar and Settings can run against local fake CalDAV and Graph servers. Never point a
  lab at the real keyring or at real accounts; activated services inherit the bus daemon's environment, so start a
  private bus daemon under the lab's own `HOME`.

Not yet verified against the real Google and Microsoft servers: that needs a person signing in.
