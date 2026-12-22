# Layer-shell XML is distributed by swaywm/wlr-protocols; its license is included in the XML.
core_deps += [dependency('pangocairo'), dependency('gdk-pixbuf-2.0'), dependency('pixman-1'), dependency('libinput', required: false)]
scanner = find_program('wayland-scanner')
# wlroots 0.20 headers include the protocol enum headers that wayland-protocols
# installs (for example <wayland-protocols/xdg-shell-enum.h>). Its pkg-config file
# names the include directory but has no Cflags, so add it when it is not a system one.
wl_protocols = dependency('wayland-protocols', version: '>=1.47')
wl_protocols_inc = wl_protocols.get_variable(pkgconfig: 'includedir', default_value: '/usr/include')
if wl_protocols_inc != '/usr/include'
  core_deps += declare_dependency(compile_args: ['-I' + wl_protocols_inc])
endif
fg_wayland_sources = files('server.c', 'windows.c', 'input.c', 'overview.c', 'outputs.c', 'lock.c', 'tray.c', 'motion.c', 'aside.c', 'hotcorners.c', 'card.c', 'workspaces.c', 'session.c', 'interop.c', 'corners.c', 'borders.c', 'toplevels.c', 'gamma.c', 'dockwatch.c', 'pip.c', 'gestures.c', 'sync.c', 'decor.c', 'switcher.c', 'activation.c', 'constraints.c', 'globalkeys.c')
fg_wayland_sources += files('text-input.c')
test('virtual DRM output pacing', executable('test-virtual-pacing', '../../tests/virtual-pacing.c',
  dependencies: dependency('glib-2.0'), build_by_default: false))
# Stillo's own protocol: the screenshot tool asks where the visible windows are.
fg_wayland_sources += custom_target('stillo-window-list-v1-protocol.h', input: 'stillo-window-list-v1.xml',
  output: 'stillo-window-list-v1-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
fg_wayland_sources += custom_target('stillo-window-list-v1-protocol.c', input: 'stillo-window-list-v1.xml',
  output: 'stillo-window-list-v1-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
# Push to talk and other shortcuts an app may use everywhere, offered to Stillo's GlobalShortcuts portal only.
fg_wayland_sources += custom_target('stillo-global-shortcuts-v1-protocol.h', input: 'stillo-global-shortcuts-v1.xml',
  output: 'stillo-global-shortcuts-v1-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
fg_wayland_sources += custom_target('stillo-global-shortcuts-v1-protocol.c', input: 'stillo-global-shortcuts-v1.xml',
  output: 'stillo-global-shortcuts-v1-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
# Desktop control for the optional agent overlay, offered to stillo-agent only.
fg_wayland_sources += custom_target('stillo-agent-input-v1-protocol.h', input: 'stillo-agent-input-v1.xml',
  output: 'stillo-agent-input-v1-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
fg_wayland_sources += custom_target('stillo-agent-input-v1-protocol.c', input: 'stillo-agent-input-v1.xml',
  output: 'stillo-agent-input-v1-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
# xdg-activation is served by Stillo itself (activation.c), not by wlroots.
xdg_activation_xml = wl_protocols.get_variable(pkgconfig: 'pkgdatadir') / 'staging/xdg-activation/xdg-activation-v1.xml'
fg_wayland_sources += custom_target('xdg-activation-v1-protocol.h', input: xdg_activation_xml,
  output: 'xdg-activation-v1-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
fg_wayland_sources += custom_target('xdg-activation-v1-protocol.c', input: xdg_activation_xml,
  output: 'xdg-activation-v1-protocol.c', command: [scanner, 'private-code', '@INPUT@', '@OUTPUT@'])
fg_wayland_sources += custom_target('wlr-layer-shell-unstable-v1-protocol.h', input: 'wlr-layer-shell-unstable-v1.xml',
  output: 'wlr-layer-shell-unstable-v1-protocol.h', command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@'])
