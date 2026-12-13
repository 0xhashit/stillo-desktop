executable('stillo-displays', ['main.c', 'editor.c', 'backend.c'],
    dependencies: [dependency('gtk+-3.0'), dependency('gtk-layer-shell-0', version: '>=0.6'),
                   dependency('x11'), dependency('xrandr'), meson.get_compiler('c').find_library('m', required: false)],
    install: true)
test('display identity, profiles, mirroring and rollback',
     executable('test-displays', ['../../tests/displays.c', 'backend.c'],
                dependencies: [dependency('gio-2.0'), dependency('x11'), dependency('xrandr'),
                               meson.get_compiler('c').find_library('m', required: false)], build_by_default: false))
