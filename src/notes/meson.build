# Stillo Notes ships as its own package (stillo-notes); see packaging/arch/PKGBUILD.
notes_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
executable('stillo-notes',
  ['main.c', 'window.c', 'quick.c', 'editor.c', 'store.c', 'actions.c', 'voice.c', 'agent.c', 'notion.c', 'sync.c', 'transcribe.c', 'voices.c', 'whisper.c'],
  dependencies: [dependency('gtk+-3.0'), dependency('gio-unix-2.0'), dependency('json-glib-1.0'),
                 dependency('libsoup-3.0'), dependency('libsecret-1'),
                 meson.get_compiler('c').find_library('m', required: false)],
  c_args: ['-DSTILLO_LIBEXEC="' + notes_libexec + '"'],
  install: true)
install_data('org.stillo.Notes.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Notes.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
install_data('org.stillo.notes.gschema.xml', install_dir: get_option('datadir') / 'glib-2.0' / 'schemas')
# The desktop side (widget, overview search, Super+N) is a plugin, so it follows the plugin rules: one process,
# turned on and off in Settings.
install_data('plugin/org.stillo.NotesDesktop.plugin', install_dir: get_option('datadir') / 'stillo/plugins')
install_data('plugin/notes-desktop.py', install_dir: get_option('datadir') / 'stillo/plugins', install_mode: 'rwxr-xr-x')
store_test = executable('test-notes-store', ['store-test.c', 'store.c'],
  dependencies: [dependency('gtk+-3.0')], build_by_default: false)
test('notes: files, titles, folders and Recently Deleted', store_test)
