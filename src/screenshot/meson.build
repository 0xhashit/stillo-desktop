# stillo-screenshot: captures, the capture bar, markup and screen recordings.
shot_scanner = find_program('wayland-scanner')
shot_protocols = []
foreach xml : ['wlr-screencopy-unstable-v1.xml', '../wayland/stillo-window-list-v1.xml',
               dependency('wayland-protocols').get_variable('pkgdatadir') / 'unstable/xdg-output/xdg-output-unstable-v1.xml']
  base = xml.split('/')[-1].replace('.xml', '')
  shot_protocols += custom_target('shot-' + base + '-header', input: xml, output: base + '-client-protocol.h',
                                  command: [shot_scanner, 'client-header', '@INPUT@', '@OUTPUT@'])
  shot_protocols += custom_target('shot-' + base + '-code', input: xml, output: base + '-protocol.c',
                                  command: [shot_scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
endforeach
executable('stillo-screenshot', ['main.c', 'capture.c', 'overlay.c', 'output.c', 'editor.c', 'record.c'] + shot_protocols,
  dependencies: [dependency('gtk+-3.0'), dependency('gtk+-wayland-3.0'), dependency('gtk+-x11-3.0'),
                 dependency('gtk-layer-shell-0', version: '>=0.6'), dependency('wayland-client'),
                 dependency('cairo-xlib'), dependency('x11'),
                 meson.get_compiler('c').find_library('m', required: false)],
  install: true)
install_data('org.stillo.Screenshot.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Screenshot.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('org.stillo.screenshot.gschema.xml', install_dir: get_option('datadir') / 'glib-2.0/schemas')
