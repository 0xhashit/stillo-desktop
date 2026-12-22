# Adwaita without its unfocused-window styling, so windows keep their colours when they lose focus.
gtk3_library = dependency('gtk+-3.0').get_variable(pkgconfig: 'libdir') / 'libgtk-3.so.0'
steady_backdrop = files('steady-backdrop.py')
gresource = find_program('gresource')
# Every color theme in Settings, light and dark: the same colors as src/core/palette.h (tests/palettes.py checks that).
palettes = {
  'Light': ['', '#f5f5f7', '#ececee', '#ffffff', '#1d1d1f', '#6e6e73', '#c7c7cc', '#007aff', '#ffffff'],
  'Dark': ['-dark', '#1e1e20', '#2c2c2e', '#252527', '#f2f2f7', '#a1a1a6', '#48484a', '#0a84ff', '#ffffff'],
  'Graphite-Light': ['', '#f5f5f6', '#ebebec', '#ffffff', '#1d1d1f', '#6c6c70', '#c6c6ca', '#5f5f66', '#ffffff'],
  'Graphite-Dark': ['-dark', '#1c1c1d', '#2a2a2b', '#232324', '#f2f2f4', '#a2a2a6', '#474749', '#7b7b84', '#ffffff'],
  'Slate-Light': ['', '#f3f5f8', '#e8ecf1', '#ffffff', '#1a2230', '#5f6a7b', '#c3cbd6', '#3f6c9e', '#ffffff'],
  'Slate-Dark': ['-dark', '#1a1e25', '#272d37', '#20252d', '#eef2f7', '#9aa5b5', '#434c5a', '#4f83bd', '#ffffff'],
  'Indigo-Light': ['', '#f6f5f9', '#ecebf2', '#ffffff', '#1e1c28', '#6b6878', '#c9c6d4', '#5856d6', '#ffffff'],
  'Indigo-Dark': ['-dark', '#1d1c23', '#2b2a34', '#24232b', '#f3f2f9', '#a5a2b3', '#484655', '#706ee8', '#ffffff'],
  'Rose-Light': ['', '#f9f6f7', '#f0ebed', '#ffffff', '#271d21', '#74666b', '#d2c7cb', '#b0476a', '#ffffff'],
  'Rose-Dark': ['-dark', '#221d1f', '#30292c', '#292326', '#f8f2f4', '#b3a4a9', '#4f4448', '#c75c7f', '#ffffff'],
  'Sand-Light': ['', '#f8f5f0', '#efeae2', '#fffdfa', '#2a241c', '#736959', '#d3cabd', '#96601f', '#ffffff'],
  'Sand-Dark': ['-dark', '#201d19', '#2e2a25', '#27231f', '#f6f1e9', '#b0a698', '#4e473e', '#d79a4e', '#241503'],
  'Ubuntu-Light': ['', '#faf8f8', '#f0ebed', '#ffffff', '#291e26', '#71636b', '#d2c8ce', '#bf3c0d', '#ffffff'],
  'Ubuntu-Dark': ['-dark', '#262127', '#352d36', '#302a31', '#faf6f8', '#bcaeb9', '#534853', '#ff8858', '#301308'],
}
foreach tone, palette : palettes
  colors = configuration_data()
  colors.set('base', palette[0])
  base_tone = tone.split('-')[-1]
  # All palettes share the installed GTK resource for their light or dark variant.
  prefix = tone == base_tone ? '' : '../../Stillo-' + base_tone + '/gtk-3.0/'
  colors.set('adwaita', prefix + 'Stillo-' + base_tone + '-adwaita.css')
  colors.set('background', palette[1])
  colors.set('surface', palette[2])
  colors.set('view', palette[3])
  colors.set('ink', palette[4])
  colors.set('muted', palette[5])
  colors.set('border', palette[6])
  colors.set('accent', palette[7])
  colors.set('on_accent', palette[8])
  # Apps that ask for GTK's own color names follow the theme too; the default keeps Adwaita's greys there.
  colors.set('named', tone == base_tone ? '' : '''@define-color theme_bg_color @stillo_bg;
@define-color theme_base_color @stillo_view;
@define-color theme_fg_color @stillo_ink;
@define-color theme_text_color @stillo_ink;
''')
  css = configure_file(input: 'gtk.css.in', output: 'Stillo-' + tone + '.css', configuration: colors)
  theme_dir = get_option('datadir') / 'themes' / ('Stillo-' + tone) / 'gtk-3.0'
  install_data(css, install_dir: theme_dir, rename: 'gtk.css')
  install_data('gtk-dark.css', install_dir: theme_dir)
  if tone != base_tone
    continue
  endif
  custom_target('Stillo-' + tone + '-adwaita',
    output: 'Stillo-' + tone + '-adwaita.css',
    command: [find_program('python3'), steady_backdrop, gtk3_library,
              '/org/gtk/libgtk/theme/Adwaita/gtk-contained' + palette[0] + '.css', '@OUTPUT@'],
    depend_files: [gtk3_library],
    install: true, install_dir: theme_dir, install_tag: 'runtime')
endforeach
install_data('dconf-profile', install_dir: get_option('datadir') / 'stillo')
install_data('stillo-portals.conf', install_dir: get_option('datadir') / 'xdg-desktop-portal')
install_data('stillo-wayland-portals.conf', install_dir: get_option('datadir') / 'stillo/xdg-wayland/xdg-desktop-portal',
             rename: 'stillo-portals.conf')
