installer_share = get_option('datadir') / 'stillo'
installer_data = get_option('prefix') / installer_share
executable(
  'stillo-installer',
  ['main.c', 'zones.c', 'install.c', 'map.c', 'disks.c', 'apps.c'],
  dependencies: [dependency('gtk+-3.0'), dependency('gio-2.0')],
  c_args: ['-DSTILLO_LIBEXEC="' + platform_dir + '"', '-DSTILLO_INSTALLER_CSS="' + (installer_data / 'installer.css') + '"',
           '-DSTILLO_SETTINGS_CSS="' + (installer_data / 'settings.css') + '"',
           '-DSTILLO_DATA_DIR="' + installer_data + '"',
           '-DSTILLO_DCONF_PROFILE="' + (installer_data / 'dconf-profile') + '"',
           '-DSTILLO_VERSION="' + meson.project_version() + '"'],
  install: true,
)
install_data('installer.css', 'world.map', install_dir: installer_share)
install_data('org.stillo.Installer.desktop', install_dir: get_option('datadir') / 'applications')
installer_icon = ubuntu_theme ? '../../data/art/icons/stillo-ubuntu.svg' : 'org.stillo.Installer.svg'
install_data(installer_icon, install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps',
             rename: 'org.stillo.Installer.svg')
test('installer package warnings', executable('test-installer-warning',
  ['../../tests/installer-warning.c', 'install.c', 'apps.c'],
  c_args: ['-DSTILLO_LIBEXEC="' + platform_dir + '"'],
  dependencies: dependency('gio-2.0'), build_by_default: false))
if system_backend == 'apt'
  install_data('stillo-install-apt', install_dir: platform_dir, install_mode: 'rwxr-xr-x')
endif
