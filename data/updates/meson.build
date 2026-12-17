# stillo-updates: automatic updates, the kernel choice and restart prompts for Stillo Linux. Packaged
# separately for pacman and APT.
updates_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
updates_conf = configuration_data()
updates_conf.set('LIBEXEC', updates_libexec)
updates_conf.set('SYSCONFDIR', get_option('prefix') / get_option('sysconfdir'))
configure_file(input: 'stillo-updates.in', output: 'stillo-updates', configuration: updates_conf,
               install: true, install_dir: updates_libexec, install_mode: 'rwxr-xr-x')
systemd_system = get_option('prefix') / 'lib/systemd/system'
systemd_user = get_option('prefix') / 'lib/systemd/user'
foreach unit : ['stillo-updates.service', 'stillo-updates-mark.service']
  configure_file(input: unit + '.in', output: unit, configuration: updates_conf, install: true,
                 install_dir: systemd_system)
endforeach
install_data('stillo-updates.timer', install_dir: systemd_system)
configure_file(input: 'stillo-updates-notify.service.in', output: 'stillo-updates-notify.service',
               configuration: updates_conf, install: true, install_dir: systemd_user)
install_data('stillo-updates-notify.path', 'stillo-updates-notify.timer', install_dir: systemd_user)
if system_backend == 'pacman'
  foreach hook : ['95-stillo-boot-entries.hook', '96-stillo-restart-check.hook']
    configure_file(input: hook + '.in', output: hook, configuration: updates_conf, install: true,
                   install_dir: get_option('prefix') / 'share/libalpm/hooks')
  endforeach
elif system_backend == 'apt'
  install_data('apt-updates', install_dir: updates_libexec, install_mode: 'rwxr-xr-x')
  configure_file(input: 'apt.conf.in', output: '80stillo-updates', configuration: updates_conf,
                 install: true, install_dir: get_option('sysconfdir') / 'apt/apt.conf.d')
endif
configure_file(input: 'org.stillo.updates.policy.in', output: 'org.stillo.updates.policy', configuration: updates_conf,
               install: true, install_dir: get_option('datadir') / 'polkit-1/actions')
install_data('updates.conf', install_dir: get_option('sysconfdir') / 'stillo')
install_data('org.stillo.Updates.svg', install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
