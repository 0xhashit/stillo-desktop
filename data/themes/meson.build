# Adwaita without its unfocused-window styling, so windows keep their colours when they lose focus.
gtk3_library = dependency('gtk+-3.0').get_variable(pkgconfig: 'libdir') / 'libgtk-3.so.0'
steady_backdrop = files('steady-backdrop.py')
gresource = find_program('gresource')
foreach tone, palette : {
  'Light': ['', '#f5f5f7', '#ececee', '#ffffff', '#1d1d1f', '#6e6e73', '#c7c7cc', '#007aff', '#ffffff'],
  'Dark': ['-dark', '#1e1e20', '#2c2c2e', '#252527', '#f2f2f7', '#a1a1a6', '#48484a', '#0a84ff', '#ffffff'],
}
  colors = configuration_data()
  colors.set('base', palette[0])
  colors.set('adwaita', 'Stillo-' + tone + '-adwaita.css')
  colors.set('background', palette[1])
  colors.set('surface', palette[2])
  colors.set('view', palette[3])
  colors.set('ink', palette[4])
  colors.set('muted', palette[5])
  colors.set('border', palette[6])
  colors.set('accent', palette[7])
  colors.set('on_accent', palette[8])
  css = configure_file(input: 'gtk.css.in', output: 'Stillo-' + tone + '.css', configuration: colors)
  theme_dir = get_option('datadir') / 'themes' / ('Stillo-' + tone) / 'gtk-3.0'
  install_data(css, install_dir: theme_dir, rename: 'gtk.css')
  custom_target('Stillo-' + tone + '-adwaita',
    output: 'Stillo-' + tone + '-adwaita.css',
    command: [find_program('python3'), steady_backdrop, gtk3_library,
              '/org/gtk/libgtk/theme/Adwaita/gtk-contained' + palette[0] + '.css', '@OUTPUT@'],
    depend_files: [gtk3_library],
    install: true, install_dir: theme_dir, install_tag: 'runtime')
  install_data('gtk-dark.css', install_dir: theme_dir)
endforeach
install_data('dconf-profile', install_dir: get_option('datadir') / 'stillo')
install_data('stillo-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('stillo-wayland-portals.conf', install_dir: get_option('datadir') / 'stillo/xdg-wayland/xdg-desktop-portal',
             rename: 'stillo-portals.conf')
