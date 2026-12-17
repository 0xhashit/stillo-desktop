install_data('org.stillo.desktop.gschema.xml', 'org.stillo.dock.gschema.xml', '30-stillo.gschema.override', install_dir: get_option('datadir') / 'glib-2.0/schemas')
if ubuntu_theme
  install_data('31-stillo-ubuntu.gschema.override', install_dir: get_option('datadir') / 'glib-2.0/schemas')
endif
install_data('stillo-mimeapps.list', install_dir: get_option('datadir') / 'applications')
gnome = import('gnome')
gnome.post_install(glib_compile_schemas: true, update_desktop_database: true)

install_data('uca.xml', install_dir: get_option('datadir') / 'stillo/xdg/Thunar')
install_data('stillo-xdg-terminals.list', install_dir: get_option('datadir') / 'xdg-terminal-exec')
install_data('dunstrc', install_dir: get_option('datadir') / 'stillo/xdg/dunst')
install_data('xdg-desktop-portal-wlr.conf', install_dir: get_option('sysconfdir') / 'xdg/xdg-desktop-portal-wlr',
             rename: 'Stillo')
