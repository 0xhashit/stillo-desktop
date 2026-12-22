shell_deps = [
  motion_dep,
  dependency('gtk-layer-shell-0', version: '>=0.6'),
  dependency('gio-unix-2.0'),
  dependency('x11'),
  dependency('xcb'),
  dependency('xcomposite'),
  dependency('xrender'),
  dependency('xrandr'),
  dependency('xfixes'),
  dependency('libnm', version: '>=1.24'),
  meson.get_compiler('c').find_library('m', required: false),
]
shell_deps += [dependency('gtk+-wayland-3.0'), dependency('wayland-client')]
shell_scanner = find_program('wayland-scanner')
toplevel_xml = 'wlr-foreign-toplevel-management-unstable-v1.xml'
toplevel_protocol = [
  custom_target('toplevel-client-header', input: toplevel_xml,
                output: 'wlr-foreign-toplevel-management-unstable-v1-client-protocol.h',
                command: [shell_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('toplevel-client-code', input: toplevel_xml,
                output: 'wlr-foreign-toplevel-management-unstable-v1-protocol.c',
                command: [shell_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
xdg_output_xml = dependency('wayland-protocols').get_variable('pkgdatadir') / 'unstable/xdg-output/xdg-output-unstable-v1.xml'
gamma_xml = 'wlr-gamma-control-unstable-v1.xml'
toplevel_protocol += [
  custom_target('gamma-client-header', input: gamma_xml,
                output: 'wlr-gamma-control-unstable-v1-client-protocol.h',
                command: [shell_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('gamma-client-code', input: gamma_xml,
                output: 'wlr-gamma-control-unstable-v1-protocol.c',
                command: [shell_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
data_control_xml = dependency('wayland-protocols').get_variable('pkgdatadir') / 'staging/ext-data-control/ext-data-control-v1.xml'
toplevel_protocol += [
  custom_target('data-control-client-header', input: data_control_xml,
                output: 'ext-data-control-v1-client-protocol.h',
                command: [shell_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('data-control-client-code', input: data_control_xml,
                output: 'ext-data-control-v1-protocol.c',
                command: [shell_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
toplevel_protocol += [
  custom_target('xdg-output-client-header', input: xdg_output_xml,
                output: 'xdg-output-unstable-v1-client-protocol.h',
                command: [shell_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('xdg-output-client-code', input: xdg_output_xml,
                output: 'xdg-output-unstable-v1-protocol.c',
                command: [shell_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
shell_args = ['-DSTILLO_DATA_DIR="' + (get_option('prefix') / get_option('datadir') / 'stillo') + '"',
              '-DSTILLO_LIBEXEC="' + (get_option('prefix') / get_option('libexecdir') / 'stillo') + '"'] + dynamic_args
shell_deps += [heif_dep]
menu_dep = dependency('dbusmenu-gtk3-0.4', required: false)
if menu_dep.found()
  shell_deps += [menu_dep]
  shell_args += ['-DHAVE_DBUSMENU']
endif
executable('stillo-shell', ['hover-probe.c', 'main.c', 'access.c', 'session.c', 'launcher.c', 'overview-motion.c', 'panel-motion.c', 'filesearch.c', 'tray.c', 'x11-previews.c', 'xsettings.c', 'dock.c', 'pinned-apps.c', 'tasks.c', 'profiles.c', 'profile-links.c', 'plugin-search.c', 'quick-settings.c', 'status-panel.c', 'status-network.c', 'status-sound.c', 'status-bluetooth.c', 'status-battery.c', 'status-device-battery.c', 'status-phone.c', 'phone.c', 'phone-clipboard.c', 'clipboard-guard.c', 'clip-clean.c', 'night-light.c', 'notification-center.c', 'outside-catcher.c', 'calendar-events.c', 'banners.c', 'notification-apps.c', 'plugin-shortcuts.c', 'media-keys.c', 'desktop-widgets.c', '../plugins/api.c', 'outputs.c', 'background.c', 'dynamic.c', 'badges.c', '../plugins/supervisor.c'] + toplevel_protocol,
  dependencies: shell_deps, c_args: shell_args, install: true)

install_data('stillo-notification-sound', install_dir: get_option('libexecdir') / 'stillo', install_mode: 'rwxr-xr-x')

executable('stillo-window-menu', 'window-menu.c',
  dependencies: [dependency('gtk+-3.0'), dependency('gtk+-wayland-3.0'), dependency('gtk-layer-shell-0', version: '>=0.6')],
  install: true)

file_search_test = executable('test-file-search', ['filesearch.c', 'filesearch-test.c'],
  dependencies: dependency('gio-2.0'), build_by_default: false)
test('file search respects scope, symlinks, and cancellation', file_search_test)
# The Dark Style pill's half-filled circle (neither Papirus nor every Adwaita ships dark-mode-symbolic).
install_data('stillo-battery-low.svg', 'stillo-dark-style-symbolic.svg', 'stillo-widgets-symbolic.svg', install_dir: get_option('datadir') / 'icons' / 'hicolor' / 'scalable' / 'status')
badges_test = executable('test-badges', ['../../tests/badges.c', 'badges.c'],
                         dependencies: [dependency('gtk+-3.0'), dependency('gio-unix-2.0')], build_by_default: false)
dbus_run_session = find_program('dbus-run-session', required: false)
if dbus_run_session.found()
  test('dock badges from launcher entries and notifications', dbus_run_session, args: ['--', badges_test])
  phone_test = executable('test-phone', ['../../tests/phone.c', 'phone.c'],
                          dependencies: dependency('gio-2.0'), include_directories: include_directories('.'),
                          build_by_default: false)
  test('phone client reads and drives Valent over D-Bus', dbus_run_session, args: ['--', phone_test])
endif
clip_clean_test = executable('test-clip-clean', ['../../tests/clip-clean.c', 'clip-clean.c'],
                             dependencies: dependency('glib-2.0'), include_directories: include_directories('.'),
                             build_by_default: false)
test('clipboard cleaning removes hidden characters and keeps real text', clip_clean_test)

xvfb_run = find_program('xvfb-run', required: false)
if xvfb_run.found() and dbus_run_session.found()
  animation_test = executable('test-shell-animation', ['../../tests/shell-animation.c', 'overview-motion.c', 'panel-motion.c'],
                              dependencies: motion_dep, include_directories: include_directories('.'),
                              build_by_default: false)
  test('shell panel reversal and reduced motion', dbus_run_session,
       args: ['--', xvfb_run.full_path(), '-a', animation_test],
       env: ['GDK_BACKEND=x11', 'GSETTINGS_BACKEND=memory', 'NO_AT_BRIDGE=1'])
endif
