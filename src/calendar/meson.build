# stillo-calendar: events from Google, Microsoft 365 and CalDAV accounts (through GNOME Online Accounts) for the
# top bar's calendar and event reminders. Optional: built only when its libraries are present, and packaged
# on its own (stillo-calendar), so the desktop does not depend on GNOME Online Accounts.
calendar_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
calendar_core = static_library('stillo-calendar-sources', 'sources.c',
  dependencies: [dependency('gio-2.0'), dependency('libsoup-3.0'), dependency('json-glib-1.0'),
                 dependency('libxml-2.0'), dependency('libical')])
calendar_core_dep = declare_dependency(link_with: calendar_core,
  dependencies: [dependency('gio-2.0'), dependency('libsoup-3.0'), dependency('libical')],
  include_directories: include_directories('.'))
executable('stillo-calendar', 'calendar.c',
  dependencies: [calendar_core_dep, dependency('goa-1.0')],
  c_args: ['-DSTILLO_LIBEXEC="' + calendar_libexec + '"'],
  install: true, install_dir: get_option('libexecdir') / 'stillo')
executable('stillo-online-accounts', 'online-accounts.c',
  dependencies: [dependency('goa-backend-1.0'), dependency('gtk4'), dependency('libadwaita-1')],
  install: true, install_dir: get_option('libexecdir') / 'stillo')
service_conf = configuration_data()
service_conf.set('LIBEXEC', calendar_libexec)
configure_file(input: 'org.stillo.Calendar.service.in', output: 'org.stillo.Calendar.service',
               configuration: service_conf, install_dir: get_option('datadir') / 'dbus-1/services')
calendar_test = executable('test-calendar-ics', '../../tests/calendar-ics.c',
                           dependencies: calendar_core_dep, build_by_default: false)
test('calendar events, recurring, all-day, zoned and moved', calendar_test, env: ['TZ=Europe/Berlin'])
test('calendar events in another time zone', calendar_test, env: ['TZ=America/Los_Angeles'], suite: 'calendar')
