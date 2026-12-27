project('stillo', 'c', version: '0.1.0', meson_version: '>=1.3',
        default_options: ['c_std=c17', 'warning_level=2'])

# wlroots 0.20 installs versioned names (wlroots-0.20.pc, include/wlroots-0.20).
wlroots = dependency('wlroots-0.20', version: ['>=0.20.0', '<0.21.0'])
# A private wlroots prefix (the Ubuntu lab guest builds one in /opt) is found through stillo-core's RUNPATH.
wlroots_libdir = wlroots.get_variable(pkgconfig: 'libdir')
core_rpath = wlroots_libdir.startswith('/usr/') ? '' : wlroots_libdir
core_deps = [
  dependency('gio-2.0'), dependency('gio-unix-2.0'), wlroots,
  dependency('wayland-server'), dependency('xkbcommon'), dependency('xcb'),
  dependency('xcb-keysyms'), dependency('xcb-randr'), dependency('xcb-icccm'),
  dependency('cairo-xcb'), dependency('pangocairo'), dependency('xcb-composite'), dependency('xcb-shape'),
  dependency('xcb-xinput'), meson.get_compiler('c').find_library('m', required: false),
]
# The apps (Terminal, System Monitor, Files, Agent, Backups, Drivers) also live in their own repositories. A
# checkout of the desktop alone builds without them; with their folders in place the whole family builds here.
fs = import('fs')
subdir('data/platform')
subdir('src/wayland')
executable('stillo-core', ['src/core/main.c', 'src/core/layout.c', 'src/core/hot-corners.c', 'src/core/bindings.c', 'src/core/session.c', 'src/core/pip.c', 'src/core/window-menu.c', 'src/core/gesture.c', 'src/core/double-tap.c', 'src/core/migrate.c', 'src/core/browser-guard.c', 'src/core/gpu-quirk.c', 'src/core/profile-style.c', 'src/core/switcher.c', 'src/core/switcher-paint.c', 'src/x11/x11.c', 'src/x11/switcher.c', 'src/x11/motion.c', 'src/x11/decor.c', 'src/x11/gestures.c', 'src/x11/xkb-options.c', 'src/x11/banners.c', 'src/x11/corners.c'] + fg_wayland_sources,
           dependencies: core_deps, c_args: ['-DWLR_USE_UNSTABLE',
             '-DSTILLO_CONFIG_DIR="' + (get_option('prefix') / get_option('datadir') / 'stillo/xdg') + '"',
             '-DSTILLO_DCONF_PROFILE="' + (get_option('prefix') / get_option('datadir') / 'stillo/dconf-profile') + '"',
             '-DSTILLO_BINDIR="' + (get_option('prefix') / get_option('bindir')) + '"',
             '-DSTILLO_LIBDIR="' + (get_option('prefix') / get_option('libdir')) + '"',
             '-DSTILLO_LIBEXEC="' + (get_option('prefix') / get_option('libexecdir') / 'stillo') + '"'],
           include_directories: include_directories('src/wayland'), install_rpath: core_rpath, install: true)
# macOS .heic dynamic wallpapers are read when libheif is there.
heif_dep = dependency('libheif', required: false)
dynamic_args = heif_dep.found() ? ['-DHAVE_LIBHEIF'] : []
subdir('src/motion')
subdir('src/shell')
subdir('src/tray-bridge')
foreach app : ['src/terminal', 'src/monitor']
  if fs.is_file(app / 'meson.build')
    subdir(app)
  endif
endforeach
# Stillo Files, the file manager (its own package, stillo-files). libarchive does compress and extract.
if fs.is_file('src/files/meson.build') and dependency('libarchive', required: false).found()
  subdir('src/files')
endif
subdir('src/plugins')
subdir('src/settings')
subdir('src/installer')
subdir('src/displays')
subdir('src/choose')
subdir('src/share-picker')
subdir('src/portal')
subdir('src/screenshot')
subdir('src/lock')
# The login screen is optional: build it only when its extra libraries are present.
greeter_deps_ok = true
foreach d : ['json-glib-1.0', 'gtk-layer-shell-0', 'xkbregistry']
  if not dependency(d, required: false).found()
    greeter_deps_ok = false
    message('Skipping the login screen (src/greeter): ' + d + ' not found')
  endif
endforeach
if greeter_deps_ok
  subdir('src/greeter')
endif
# Calendar sync and event reminders are optional too: they need GNOME Online Accounts and libical.
calendar_deps_ok = true
foreach d : ['goa-1.0', 'goa-backend-1.0', 'gtk4', 'libadwaita-1', 'libsoup-3.0', 'json-glib-1.0', 'libxml-2.0', 'libical']
  if not dependency(d, required: false).found()
    calendar_deps_ok = false
    message('Skipping calendar sync (src/calendar): ' + d + ' not found')
  endif
endforeach
if calendar_deps_ok
  subdir('src/calendar')
endif
# The AI agent overlay is optional: it needs WebKitGTK and friends, and ships as its own package (stillo-agent).
agent_deps_ok = fs.is_file('src/agent/meson.build')
foreach d : ['webkit2gtk-4.1', 'gtk-layer-shell-0', 'libsoup-3.0', 'json-glib-1.0', 'libsecret-1']
  if not dependency(d, required: false).found()
    agent_deps_ok = false
    message('Skipping the agent overlay (src/agent): ' + d + ' not found')
  endif
endforeach
if agent_deps_ok
  subdir('src/agent')
endif
# Backups (stillo-backup, its own package): file backups with restic and system restore points.
backup_deps_ok = fs.is_file('src/backup/meson.build')
foreach d : ['json-glib-1.0', 'libsecret-1']
  if not dependency(d, required: false).found()
    backup_deps_ok = false
    message('Skipping Backups (src/backup): ' + d + ' not found')
  endif
endforeach
# Stillo Notes (stillo-notes, its own package): notes, quick notes, dictation and agent actions.
if fs.is_file('src/notes/meson.build') and dependency('json-glib-1.0', required: false).found() and \
   dependency('libsoup-3.0', required: false).found() and dependency('libsecret-1', required: false).found()
  subdir('src/notes')
endif
# Stillo Mail (stillo-mail, its own package): an email client for IMAP accounts.
mail_deps_ok = fs.is_file('src/mail/meson.build')
foreach d : ['webkit2gtk-4.1', 'libsoup-3.0', 'libsecret-1', 'sqlite3', 'gpgme']
  if mail_deps_ok and not dependency(d, required: false).found()
    mail_deps_ok = false
    message('Skipping Mail (src/mail): ' + d + ' not found')
  endif
endforeach
if mail_deps_ok
  subdir('src/mail')
endif
if backup_deps_ok
  subdir('src/backup')
  subdir('data/backup')
endif
subdir('data/keyboard')
subdir('data/themes')
subdir('data/examples')
subdir('data/defaults')
subdir('data/app-launchers')
subdir('data/browser-policies')
subdir('data/updates')
if fs.is_file('data/drivers/meson.build')
  subdir('data/drivers')
endif

install_data('data/sessions/stillo-wayland.desktop', install_dir: get_option('datadir') / 'wayland-sessions')
install_data('data/sessions/stillo-x11.desktop', install_dir: get_option('datadir') / 'xsessions')
install_data('data/art/logo.png', 'data/art/wallpaper-dark.jpg', 'data/art/wallpaper-light.jpg',
             install_dir: get_option('datadir') / 'stillo')
# The Stillo mark as an app icon, for launchers, About pages and the login screen.
stillo_mark = ubuntu_theme ? 'data/art/icons/stillo-ubuntu.svg' : 'data/art/icons/stillo.svg'
install_data(stillo_mark, install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps', rename: 'stillo.svg')
install_data('data/art/icons/stillo-symbolic.svg', install_dir: get_option('datadir') / 'icons/hicolor/symbolic/apps')
# Wallpapers for the Background picker, which lists $XDG_DATA_DIRS/backgrounds.
install_subdir('data/backgrounds', install_dir: get_option('datadir') / 'backgrounds' / 'stillo',
               strip_directory: true, exclude_files: ['README.md'])
# Stillo's dynamic wallpapers: pictures for times of day and the XML that times them.
backgrounds_dir = get_option('datadir') / 'backgrounds' / 'stillo'
foreach set : ['hills', 'dunes']
  install_subdir('data/art/dynamic' / set, install_dir: backgrounds_dir)
endforeach
dynamic_conf = configuration_data()
dynamic_conf.set('SET_DIR', get_option('prefix') / backgrounds_dir)
dynamic_conf.set('STILLO_DIR', get_option('prefix') / get_option('datadir') / 'stillo')
foreach set : [['hills', 'Hills'], ['dunes', 'Dunes'], ['stillo', 'Stillo-Day-and-Night']]
  configure_file(input: 'data/art/dynamic' / set[0] + '.xml.in', output: set[1] + '.xml',
                 configuration: dynamic_conf, install_dir: backgrounds_dir)
endforeach
layout_test = executable('test-layout', 'tests/layout.c', 'src/core/layout.c',
                         include_directories: include_directories('src/core'), build_by_default: false)
test('snap zones, seams and workspaces', layout_test)
hot_corners_test = executable('test-hot-corners', 'tests/hot-corners.c', 'src/core/hot-corners.c', 'src/core/layout.c', 'src/core/bindings.c',
                              dependencies: [dependency('gio-2.0'), dependency('xkbcommon')],
                              include_directories: include_directories('src/core'), build_by_default: false)
test('hot corners and windows moving aside', hot_corners_test)
pip_test = executable('test-pip', 'tests/pip.c', 'src/core/pip.c', dependencies: dependency('glib-2.0'),
                      include_directories: include_directories('src/core'), build_by_default: false)
test('picture in picture size, corners and browser players', pip_test)
test('app profile of a window\'s process', executable('test-app-profile', 'tests/app-profile.c', build_by_default: false))
bindings_test = executable('test-bindings', 'tests/bindings.c', 'src/core/bindings.c',
                           dependencies: [dependency('gio-2.0'), dependency('xkbcommon')],
                           include_directories: include_directories('src/core'), build_by_default: false)
test('shortcut parsing and conflicts', bindings_test)
dynamic_test = executable('test-dynamic', 'tests/dynamic.c', 'src/shell/dynamic.c', c_args: dynamic_args,
                          dependencies: [dependency('gio-2.0'), dependency('gdk-pixbuf-2.0'), heif_dep,
                                         meson.get_compiler('c').find_library('m', required: false)],
                          build_by_default: false)
test('dynamic wallpapers: XML sets, sun times, macOS metadata, places', dynamic_test)
gesture_test = executable('test-gesture', 'tests/gesture.c', 'src/core/gesture.c',
                          dependencies: meson.get_compiler('c').find_library('m', required: false),
                          include_directories: include_directories('src/core'), build_by_default: false)
test('trackpad swipe tracking and momentum', gesture_test)
double_tap_test = executable('test-double-tap', 'tests/double-tap.c', 'src/core/double-tap.c',
                             include_directories: include_directories('src/core'), build_by_default: false)
test('double tap of Shift for the agent overlay', double_tap_test)
switcher_test = executable('test-switcher', 'tests/switcher.c', 'src/core/switcher.c',
                           dependencies: [dependency('gio-2.0'), meson.get_compiler('c').find_library('m', required: false)],
                           build_by_default: false)
test('window switcher grouping, filters, order and layout', switcher_test)
migrate_test = executable('test-migrate', 'tests/migrate.c', 'src/core/migrate.c', dependencies: dependency('gio-2.0'),
                          include_directories: include_directories('src/core'), build_by_default: false)
test('moving Fagran settings and plugins to Stillo', migrate_test)
browser_guard_test = executable('test-browser-guard', 'tests/browser-guard.c', 'src/core/browser-guard.c',
                                dependencies: dependency('gio-2.0'), include_directories: include_directories('src/core'),
                                build_by_default: false)
test('browser login databases are copied before a session starts', browser_guard_test)
gpu_quirk_test = executable('test-gpu-quirk', 'tests/gpu-quirk.c', 'src/core/gpu-quirk.c',
                            dependencies: dependency('gio-2.0'), include_directories: include_directories('src/core'),
                            build_by_default: false)
test('Chromium and Electron use Xwayland on machines with two GPUs', gpu_quirk_test)
plugin_api_test = executable('test-plugin-api', 'tests/plugin-api.c', 'src/plugins/api.c',
                             dependencies: dependency('gio-2.0'), build_by_default: false)
test('plugins written for Fagran answer under their old names', find_program('dbus-run-session'),
     args: ['--', plugin_api_test])
plugin_header_test = executable('test-plugin-header', 'tests/plugin-header.c', dependencies: dependency('gio-2.0'),
                                c_args: ['-Wall', '-Wextra'], build_by_default: false)
test('C plugins read their settings through stillo-plugin.h', plugin_header_test)
test('color themes match, read well and default to Stillo on Arch', find_program('python3'),
     args: ['-I', files('tests/palettes.py'), meson.project_source_root()])
test('distribution detection and APT integration', find_program('python3'), args: ['-I', files('tests/distributions.py')])
