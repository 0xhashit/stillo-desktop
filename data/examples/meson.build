plugin_dir = get_option('datadir') / 'stillo/plugins'
install_data('org.stillo.example-clock.plugin', install_dir: plugin_dir)
install_data('world-clock.js', install_dir: plugin_dir, install_mode: 'rwxr-xr-x')
install_data('org.stillo.example-keep-awake.plugin', install_dir: plugin_dir)
install_data('keep-awake.py', install_dir: plugin_dir, install_mode: 'rwxr-xr-x')
install_data('PLUGINS.md', install_dir: get_option('datadir') / 'doc/stillo')

# Example plugins built on the helper libraries (src/plugins/sdk). Each folder holds a manifest and its
# program; they are installed side by side and stay off until enabled in Settings > Plugins.
examples = {
  'calculator': ['org.stillo.example-calculator.plugin', 'calculator.js'],
  'clipboard-history': ['org.stillo.example-clipboard.plugin', 'clipboard-history.py'],
  'focus-timer': ['org.stillo.example-focus.plugin', 'focus-timer.js'],
  'media-controls': ['org.stillo.example-media.plugin', 'media-controls.py'],
  'emoji': ['org.stillo.example-emoji.plugin', 'emoji.js'],
  'bookmarks': ['org.stillo.example-bookmarks.plugin', 'bookmarks.py'],
  'weather': ['org.stillo.example-weather.plugin', 'weather.py'],
  'news': ['org.stillo.example-news.plugin', 'news.py'],
}
foreach folder, files : examples
  install_data(folder / files[0], install_dir: plugin_dir)
  install_data(folder / files[1], install_dir: plugin_dir, install_mode: 'rwxr-xr-x')
endforeach
install_data('emoji/emoji-data.txt', install_dir: plugin_dir)
test('example plugins', find_program('dbus-run-session'), args: ['--', find_program('python3').full_path(),
  files('check-examples.py'), meson.current_source_dir(), meson.project_source_root() / 'src/plugins/sdk'],
  timeout: 120)

compat_host = executable('stillo-plugin-compat-host', ['compat-v1/host.c', '../../src/plugins/supervisor.c'],
  dependencies: dependency('gio-unix-2.0'), build_by_default: false)
# A frozen external plugin written in C. Never installed; the test copies it beside its manifest, which was
# released under the Fagran name and runs ./fagran-plugin-compat-c.
compat_c_fixture = executable('fagran-plugin-compat-c', 'compat-v1/fixture-c.c', build_by_default: false)
private_bus = find_program('dbus-run-session')
python = find_program('python3')
test('plugin v1 compatibility', private_bus, args: ['--', python.full_path(),
  files('compat-v1/check.py'), compat_host,
  files('../defaults/org.stillo.desktop.gschema.xml'), compat_c_fixture], timeout: 40)
