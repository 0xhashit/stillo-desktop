installer_share = get_option('datadir') / 'stillo'
installer_data = get_option('prefix') / installer_share
executable(
  'stillo-installer',
  ['main.c', 'zones.c', 'install.c', 'map.c', 'disks.c', 'apps.c'],
  dependencies: [dependency('gtk+-3.0'), dependency('gio-2.0')],
  c_args: ['-DSTILLO_INSTALLER_CSS="' + (installer_data / 'installer.css') + '"',
           '-DSTILLO_SETTINGS_CSS="' + (installer_data / 'settings.css') + '"',
           '-DSTILLO_WALLPAPER="' + (installer_data / 'wallpaper-dark.jpg') + '"',
           '-DSTILLO_VERSION="' + meson.project_version() + '"'],
  install: true,
)
install_data('installer.css', 'world.map', install_dir: installer_share)
install_data('org.stillo.Installer.desktop', install_dir: get_option('datadir') / 'applications')
install_data('org.stillo.Installer.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
