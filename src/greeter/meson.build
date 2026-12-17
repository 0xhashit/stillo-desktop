# Stillo's login screen for greetd: an unprivileged kiosk compositor, the greeter, an admin-only settings
# helper (through polkit) and the scripts greetd runs. Nothing here replaces the current display manager;
# stillo-greeter-setup does that on request and undoes it. See docs/GREETER_SECURITY.md and docs/GREETER.md.
greeter_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
greeter_layer_xml = '../wayland/wlr-layer-shell-unstable-v1.xml'
greeter_extra = wl_protocols_inc != '/usr/include' ? [declare_dependency(compile_args: ['-I' + wl_protocols_inc])] : []
greeter_protocols = [
  custom_target('greeter-layer-shell-server-header', input: greeter_layer_xml,
                output: 'wlr-layer-shell-unstable-v1-protocol.h',
                command: [scanner, 'server-header', '@INPUT@', '@OUTPUT@']),
]
executable('stillo-greeter-compositor', ['compositor.c'] + greeter_protocols,
  dependencies: [wlroots, dependency('wayland-server'), dependency('xkbcommon'), dependency('libinput', required: false),
                 meson.get_compiler('c').find_library('m', required: false)] + greeter_extra,
  c_args: ['-DWLR_USE_UNSTABLE'],
  install_rpath: core_rpath,
  install: true, install_dir: greeter_libexec)
executable('stillo-greeter', ['main.c', 'greetd.c', 'users.c', 'sessions.c'],
  dependencies: [dependency('gtk+-3.0'), dependency('gio-unix-2.0'), dependency('json-glib-1.0'),
                 dependency('gtk-layer-shell-0', version: '>=0.6'), dependency('xkbregistry'),
                 meson.get_compiler('c').find_library('m', required: false)],
  c_args: ['-D_GNU_SOURCE', '-DSTILLO_GREETER_RUN="' + greeter_libexec / 'stillo-greeter-run' + '"',
           '-DSTILLO_DATA_DIR="' + (get_option('prefix') / get_option('datadir') / 'stillo') + '"'],
  install: true, install_dir: greeter_libexec)
executable('stillo-greeter-config', ['config-helper.c'],
  dependencies: [dependency('glib-2.0')],
  c_args: ['-D_GNU_SOURCE', '-DSTILLO_LIBEXEC="' + greeter_libexec + '"'],
  install: true, install_dir: greeter_libexec)

greeter_conf = configuration_data()
greeter_conf.set('GREETER_USER', system_backend == 'apt' ? '_greetd' : 'greeter')
greeter_conf.set('GREETER_VT', system_backend == 'apt' ? 7 : 1)
greeter_conf.set('LIBEXEC', greeter_libexec)
greeter_conf.set('BINDIR', get_option('prefix') / get_option('bindir'))
greeter_conf.set('DATADIR', get_option('prefix') / get_option('datadir'))
foreach script : ['stillo-greeter-run', 'stillo-greeter-x11']
  configure_file(input: '../../data/greeter' / script + '.in', output: script, configuration: greeter_conf,
                 install: true, install_dir: greeter_libexec, install_mode: 'rwxr-xr-x')
endforeach
foreach script : ['stillo-greeter-session', 'stillo-greeter-setup']
  configure_file(input: '../../data/greeter' / script + '.in', output: script, configuration: greeter_conf,
                 install: true, install_dir: get_option('bindir'), install_mode: 'rwxr-xr-x')
endforeach
configure_file(input: '../../data/greeter/greetd.toml.in', output: 'greetd.toml', configuration: greeter_conf,
               install: true, install_dir: get_option('datadir') / 'stillo/greeter')
configure_file(input: '../../data/greeter/org.stillo.greeter.policy.in', output: 'org.stillo.greeter.policy',
               configuration: greeter_conf, install: true, install_dir: get_option('datadir') / 'polkit-1/actions')
greeter_pam = system_backend == 'apt' ? 'stillo-greeter-apt' : 'stillo-greeter'
install_data('../../data/pam/' + greeter_pam, rename: 'stillo-greeter', install_dir: get_option('sysconfdir') / 'pam.d')
configure_file(input: '../../data/greeter/greeter.conf', output: 'greeter.conf',
               configuration: {'ACCENT': ubuntu_theme ? '#e95420' : '#0a84ff'},
               install: true, install_dir: get_option('sysconfdir') / 'stillo')
configure_file(input: '../../data/greeter/stillo-greeter.tmpfiles', output: 'stillo-greeter.conf',
               configuration: greeter_conf, install: true,
             install_dir: get_option('prefix') / 'lib/tmpfiles.d')
