# Launchers for apps that need a session-wide fix; core puts this directory first in PATH.
launchers_dir = get_option('prefix') / get_option('libdir') / 'stillo' / 'app-launchers'
install_data('portal-free-launcher', install_dir: launchers_dir, install_mode: 'rwxr-xr-x')
foreach app : ['bitwarden-desktop', '1password']
  install_symlink(app, pointing_to: 'portal-free-launcher', install_dir: launchers_dir)
endforeach
