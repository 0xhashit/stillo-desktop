# xdg-desktop-portal-stillo: the GlobalShortcuts portal (push to talk and other shortcuts an app may use
# while another has the focus) for Stillo's Wayland session. Settings > Keyboard lists what it allowed.
portal_scanner = find_program('wayland-scanner')
portal_xml = meson.project_source_root() / 'src/wayland/stillo-global-shortcuts-v1.xml'
portal_protocol = [
  custom_target('portal-global-shortcuts-header', input: portal_xml, output: 'stillo-global-shortcuts-v1-client-protocol.h',
                command: [portal_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('portal-global-shortcuts-code', input: portal_xml, output: 'stillo-global-shortcuts-v1-client.c',
                command: [portal_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
portal_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
executable('xdg-desktop-portal-stillo', ['main.c', 'app-shortcuts.c'] + portal_protocol,
  dependencies: [dependency('gtk+-3.0'), dependency('gio-unix-2.0'), dependency('wayland-client'), dependency('xkbcommon')],
  install: true, install_dir: portal_libexec)
portal_conf = configuration_data({'libexec': portal_libexec})
configure_file(input: 'org.freedesktop.impl.portal.desktop.stillo.service.in',
               output: 'org.freedesktop.impl.portal.desktop.stillo.service', configuration: portal_conf,
               install_dir: get_option('datadir') / 'dbus-1/services')
install_data('stillo.portal', install_dir: get_option('datadir') / 'xdg-desktop-portal/portals')
app_shortcuts_test = executable('test-app-shortcuts', ['../../tests/app-shortcuts.c', 'app-shortcuts.c'],
                                dependencies: [dependency('glib-2.0'), dependency('xkbcommon')],
                                include_directories: include_directories('.'), build_by_default: false)
test('GlobalShortcuts triggers parse and read as people write them', app_shortcuts_test)
