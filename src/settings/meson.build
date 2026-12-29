settings_data = get_option('datadir') / 'stillo'
# Settings > Users takes photos with the camera through GStreamer when it is there.
camera_deps = [dependency('gstreamer-app-1.0', required: false),
               dependency('gstreamer-video-1.0', required: false)]
camera_args = camera_deps[0].found() and camera_deps[1].found() ? ['-DHAVE_GSTREAMER'] : []
# Settings > Agent talks JSON with the optional stillo-agent; without json-glib the page stays hidden.
settings_json = dependency('json-glib-1.0', required: false)
camera_args += settings_json.found() ? ['-DHAVE_JSON_GLIB'] : []
executable('stillo-settings', ['settings.c', 'rows.c', 'network.c', 'network-details.c', 'devices.c', 'power.c', 'sound.c', 'notifications.c', 'lockscreen.c', 'loginscreen.c', 'plugins.c', 'widgets.c', 'accounts.c', 'users.c', 'users-picture.c', 'clipboard.c', 'terminal.c', 'notes.c', 'mail.c', 'updates.c', 'backup.c', 'drivers.c', 'agent.c', 'shortcuts.c', 'app-shortcuts.c', '../portal/app-shortcuts.c', 'switcher.c', 'overview.c', 'access.c', 'trackpad.c', 'dock.c', 'defaults.c', 'apps.c', 'background.c', 'fonts.c', 'colors.c', '../shell/background.c', '../shell/dynamic.c', '../shell/pinned-apps.c', '../shell/phone.c', '../shell/notification-apps.c', 'phone.c',
                               '../core/bindings.c', '../core/layout.c', '../core/hot-corners.c', '../terminal/clipboard-provider.c',
                               '../displays/editor.c', '../displays/backend.c'],
  dependencies: [motion_dep, dependency('gio-unix-2.0'), dependency('libnm', version: '>=1.20'),
                 dependency('xkbcommon'), dependency('gtk-layer-shell-0', version: '>=0.6'),
                 dependency('x11'), dependency('xrandr'), heif_dep, camera_deps, settings_json, meson.get_compiler('c').find_library('crypt'),
                 meson.get_compiler('c').find_library('util', required: false), meson.get_compiler('c').find_library('m', required: false)],
  include_directories: include_directories('../core', '../displays', '../shell', '../portal'),
  c_args: ['-DSTILLO_LIBEXEC="' + (get_option('prefix') / get_option('libexecdir') / 'stillo') + '"',
           '-DSTILLO_SETTINGS_DATA="' + (get_option('prefix') / settings_data) + '"',
           '-DSTILLO_DATA_DIR="' + (get_option('prefix') / settings_data) + '"'] + dynamic_args + camera_args,
  install: true)
install_data('settings.css', install_dir: settings_data)
install_data('org.stillo.Settings.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Settings.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
