# stillo-share-picker: xdg-desktop-portal-wlr's chooser for screen sharing (see data/defaults/xdg-desktop-portal-wlr.conf).
picker_scanner = find_program('wayland-scanner')
picker_staging = dependency('wayland-protocols').get_variable('pkgdatadir') / 'staging'
picker_protocols = []
foreach name : ['ext-foreign-toplevel-list', 'ext-image-capture-source', 'ext-image-copy-capture']
  xml = picker_staging / name / name + '-v1.xml'
  picker_protocols += custom_target('picker-' + name + '-header', input: xml, output: name + '-v1-client-protocol.h',
                                    command: [picker_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  picker_protocols += custom_target('picker-' + name + '-code', input: xml, output: name + '-v1-protocol.c',
                                    command: [picker_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach
executable('stillo-share-picker', ['main.c', 'thumbs.c'] + picker_protocols,
  dependencies: [dependency('gtk+-3.0'), dependency('gtk+-wayland-3.0'), dependency('gtk-layer-shell-0', version: '>=0.6'),
                 dependency('gio-unix-2.0'), dependency('wayland-client'),
                 meson.get_compiler('c').find_library('m', required: false)],
  install: true)
