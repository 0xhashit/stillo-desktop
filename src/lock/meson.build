# stillo-lock: the screen locker for both sessions. See lock.h.
lock_scanner = find_program('wayland-scanner')
session_lock_xml = dependency('wayland-protocols').get_variable('pkgdatadir') / 'staging/ext-session-lock/ext-session-lock-v1.xml'
session_lock_protocol = [
  custom_target('session-lock-client-header', input: session_lock_xml,
                output: 'ext-session-lock-v1-client-protocol.h',
                command: [lock_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('session-lock-client-code', input: session_lock_xml,
                output: 'ext-session-lock-v1-protocol.c',
                command: [lock_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
viewporter_xml = dependency('wayland-protocols').get_variable('pkgdatadir') / 'stable/viewporter/viewporter.xml'
session_lock_protocol += [
  custom_target('lock-viewporter-client-header', input: viewporter_xml,
                output: 'viewporter-client-protocol.h',
                command: [lock_scanner, 'client-header', '@INPUT@', '@OUTPUT@']),
  custom_target('lock-viewporter-client-code', input: viewporter_xml,
                output: 'viewporter-protocol.c',
                command: [lock_scanner, 'private-code', '@INPUT@', '@OUTPUT@']),
]
executable('stillo-lock', ['main.c', 'auth.c', 'ui.c', 'info.c', 'wayland.c', 'x11.c', '../shell/background.c', '../shell/dynamic.c'] + session_lock_protocol,
  dependencies: [dependency('gtk+-3.0'), dependency('gio-2.0'), dependency('pangocairo'), dependency('cairo-xcb'),
                 dependency('wayland-client'), dependency('wayland-cursor'), dependency('xkbcommon'),
                 dependency('xkbcommon-x11'), dependency('xcb'), dependency('xcb-dpms'), dependency('xcb-randr'), dependency('pam'), heif_dep,
                 meson.get_compiler('c').find_library('m', required: false)],
  include_directories: include_directories('../shell'),
  c_args: ['-D_GNU_SOURCE', '-DSTILLO_DATA_DIR="' + (get_option('prefix') / get_option('datadir') / 'stillo') + '"'] + dynamic_args,
  install: true)
install_data('../../data/pam/stillo-lock', install_dir: get_option('sysconfdir') / 'pam.d')
