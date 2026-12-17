# Settings > Keyboard on Apple keyboards: a root helper for hid_apple's Fn/Control swap and F-key mode.
keyboard_libexec = get_option('prefix') / get_option('libexecdir') / 'stillo'
keyboard_conf = configuration_data()
keyboard_conf.set('LIBEXEC', keyboard_libexec)
keyboard_conf.set('SYSCONFDIR', get_option('prefix') / get_option('sysconfdir'))
configure_file(input: 'stillo-apple-keyboard.in', output: 'stillo-apple-keyboard', configuration: keyboard_conf,
               install: true, install_dir: keyboard_libexec, install_mode: 'rwxr-xr-x')
configure_file(input: 'org.stillo.keyboard.policy.in', output: 'org.stillo.keyboard.policy',
               configuration: keyboard_conf, install: true,
               install_dir: get_option('datadir') / 'polkit-1' / 'actions')
